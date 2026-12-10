#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O0,no-var-tracking,no-var-tracking-assignments")
#endif
#include "tests/coordinator_ai/unifiedteamvalue_common.h"

namespace UnifiedTeamValueTests
{
    void runShard05(ExpectFn expect)
    {
        // 27. Dynamic per-branch Pareto fills second factory with Infantry after Tank build,
        // and priority coverage covers enemy air before spamming excess Anti-Air.
        {
            constexpr int PROD_W = 10;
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
            inp.currentFunds = 16'000'000;
            inp.nextTurnIncome = 10'000'000;
            inp.friendlyDirectCapital = 0;
            inp.totalFriendlyCombatCapital = 0;
            inp.friendlyCombatUnitCount = 0;
            inp.friendlyScreenBodies = 1;
            inp.enemyDirectCapital = 9'000'000;
            inp.totalEnemyCombatCapital = 9'000'000;
            inp.enemyDirectCount = 1;
            inp.grids.push_back(grid);

            inp.enemies = {
                ProductionEnemyUnit{.tile = {7, 0}, .replacementCost = 9'000'000, .hp = static_cast<double>(UNIT_HP_STEPS),
                                    .movementPoints = 6, .minRange = 1, .maxRange = 1, .canMoveAndFire = true,
                                    .bypassesGroundScreen = true, .initialFriendlyCoverage = 0.0},
                ProductionEnemyUnit{.tile = {6, 1}, .replacementCost = 1'000'000, .hp = static_cast<double>(UNIT_HP_STEPS),
                                    .movementPoints = 3, .minRange = 1, .maxRange = 1, .canMoveAndFire = true,
                                    .canCapture = true, .captureRate = 10},
                ProductionEnemyUnit{.tile = {7, 1}, .replacementCost = 1'000'000, .hp = static_cast<double>(UNIT_HP_STEPS),
                                    .movementPoints = 3, .minRange = 1, .maxRange = 1, .canMoveAndFire = true,
                                    .canCapture = true, .captureRate = 10},
            };

            ProductionUnitTemplate inf;
            inf.unitId = QStringLiteral("INFANTRY");
            inf.cost = 1'000'000;
            inf.movementPoints = 3;
            inf.canCapture = true;
            inf.captureRate = UNIT_HP_STEPS;
            inf.hasWeapons = true;
            inf.gridId = 0;
            inf.baseDamageVsEnemy = {5.0, 55.0, 55.0};
            inf.returnDamageFromEnemy = {75.0, 55.0, 55.0};
            inf.enemyFirstStrikeVsMe = {75.0, 55.0, 55.0};
            inf.counterDamageWhenStruck = {5.0, 55.0, 55.0};
            inf.baseDamageVsTemplate = {55.0, 5.0, 5.0};

            ProductionUnitTemplate tank;
            tank.unitId = QStringLiteral("LIGHT_TANK");
            tank.cost = 7'000'000;
            tank.movementPoints = 6;
            tank.hasWeapons = true;
            tank.gridId = 0;
            tank.baseDamageVsEnemy = {-1.0, 75.0, 75.0};
            tank.returnDamageFromEnemy = {0.0, 5.0, 5.0};
            tank.enemyFirstStrikeVsMe = {55.0, 5.0, 5.0};
            tank.counterDamageWhenStruck = {6.0, 75.0, 75.0};
            tank.baseDamageVsTemplate = {75.0, 55.0, 65.0};

            ProductionUnitTemplate flak;
            flak.unitId = QStringLiteral("FLAK");
            flak.cost = 8'000'000;
            flak.movementPoints = 6;
            flak.hasWeapons = true;
            flak.gridId = 0;
            flak.baseDamageVsEnemy = {120.0, 105.0, 105.0};
            flak.returnDamageFromEnemy = {25.0, 5.0, 5.0};
            flak.enemyFirstStrikeVsMe = {25.0, 5.0, 5.0};
            flak.counterDamageWhenStruck = {120.0, 105.0, 105.0};
            flak.baseDamageVsTemplate = {105.0, 25.0, 45.0};

            inp.templates = {inf, tank, flak};
            inp.sites = {
                UnifiedProductionSite{.tile = {0, 0}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1, 2}},
                UnifiedProductionSite{.tile = {0, 1}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1, 2}},
                UnifiedProductionSite{.tile = {9, 0}, .owner = OwnerSign::Enemy, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1, 2}, .ownerAvailableFunds = 10'000'000},
            };

            UnifiedProductionModel prodModel(inp);
            const std::array<TilePoint, 2> openSites{TilePoint{0, 0}, TilePoint{0, 1}};
            const ProductionPlan plan = prodModel.planBuilds(openSites, 16'000'000);
            int flakCount = 0;
            for (const auto & ord : plan.orders)
                if (ord.unitId == QStringLiteral("FLAK")) ++flakCount;
            expect(plan.orders.size() == 2 && flakCount == 1,
                   "anti-air priority coverage test: one FLAK covers K-Heli instead of diluting over Infantries to spam 2x FLAK");
        }

        // 28. Exposed production pad E0 survival, factory capture-delay building, and screened chokepoint indirects.
        {
            constexpr int CHOKE_W = 10;
            constexpr int CHOKE_H = 1;
            MobilityCostGrid grid(CHOKE_W, CHOKE_H);
            for (int x = 0; x < CHOKE_W; ++x)
                grid.setTileCost(x, 0, 1);

            ProductionModelInput padInp;
            padInp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
            padInp.width = CHOKE_W;
            padInp.height = CHOKE_H;
            padInp.horizonTurns = 10;
            padInp.currentFunds = 6'000'000;
            padInp.nextTurnIncome = 4'000'000;
            padInp.grids.push_back(grid);
            padInp.enemies = {
                ProductionEnemyUnit{.tile = {3, 0}, .replacementCost = 16'000'000, .hp = static_cast<double>(UNIT_HP_STEPS),
                                    .movementPoints = 5, .maxRange = 1, .canMoveAndFire = true, .directAttackSlots = 1},
            };

            ProductionUnitTemplate inf;
            inf.unitId = QStringLiteral("INFANTRY");
            inf.cost = 1'000'000;
            inf.movementPoints = 3;
            inf.canCapture = true;
            inf.captureRate = UNIT_HP_STEPS;
            inf.hasWeapons = true;
            inf.gridId = 0;
            inf.baseDamageVsEnemy = {1.0};
            inf.returnDamageFromEnemy = {105.0};
            inf.enemyFirstStrikeVsMe = {150.0};
            inf.counterDamageWhenStruck = {1.0};

            ProductionUnitTemplate arty;
            arty.unitId = QStringLiteral("ARTILLERY");
            arty.cost = 6'000'000;
            arty.movementPoints = 5;
            arty.minRange = 2;
            arty.maxRange = 3;
            arty.canMoveAndFire = false;
            arty.hasWeapons = true;
            arty.gridId = 0;
            arty.baseDamageVsEnemy = {60.0};
            arty.returnDamageFromEnemy = {0.0};
            arty.enemyFirstStrikeVsMe = {150.0};
            arty.counterDamageWhenStruck = {0.0};

            ProductionUnitTemplate tank;
            tank.unitId = QStringLiteral("LIGHT_TANK");
            tank.cost = 7'000'000;
            tank.movementPoints = 6;
            tank.hasWeapons = true;
            tank.gridId = 0;
            tank.baseDamageVsEnemy = {20.0};
            tank.returnDamageFromEnemy = {85.0};
            tank.enemyFirstStrikeVsMe = {85.0};
            tank.counterDamageWhenStruck = {20.0};

            padInp.templates = {inf, arty, tank};
            padInp.sites = {
                UnifiedProductionSite{
                    .tile = {1, 0}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"),
                    .buildableTemplateIndices = {0, 1, 2}, .defenseStars = 3,
                    .enemyCanStrikeInE0 = {1}, .enemyCapperCanStepInE0 = {0},
                },
            };
            const std::array<TilePoint, 1> oneSite{TilePoint{1, 0}};
            UnifiedProductionModel campedModel(padInp);
            const ProductionPlan campedPlan = campedModel.planBuilds(oneSite, 6'000'000);
            expect(campedPlan.orders.empty(),
                   "spawn-tile E0 threat test: skips building fragile units onto a Heavy-Tank-camped factory");

            ProductionModelInput delayInp = padInp;
            delayInp.enemies = {
                ProductionEnemyUnit{.tile = {2, 0}, .replacementCost = 1'000'000, .hp = static_cast<double>(UNIT_HP_STEPS),
                                    .movementPoints = 3, .maxRange = 1, .canMoveAndFire = true,
                                    .canCapture = true, .captureRate = UNIT_HP_STEPS},
            };
            delayInp.templates[0].baseDamageVsEnemy = {55.0};
            delayInp.templates[0].returnDamageFromEnemy = {55.0};
            delayInp.templates[0].enemyFirstStrikeVsMe = {55.0};
            delayInp.templates[0].counterDamageWhenStruck = {55.0};
            delayInp.templates[1].baseDamageVsEnemy = {90.0};
            delayInp.templates[1].enemyFirstStrikeVsMe = {15.0};
            delayInp.templates[2].baseDamageVsEnemy = {75.0};
            delayInp.templates[2].enemyFirstStrikeVsMe = {5.0};
            delayInp.sites[0].enemyCapperCanStepInE0 = {1};
            UnifiedProductionModel delayModel(delayInp);
            const ProductionPlan delayPlan = delayModel.planBuilds(oneSite, 1'000'000);
            expect(delayPlan.orders.size() == 1,
                   "factory capture delay test: builds on factory to delay lone enemy capper takeover");

            ProductionModelInput chokeInp;
            chokeInp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
            chokeInp.width = CHOKE_W;
            chokeInp.height = CHOKE_H;
            chokeInp.horizonTurns = 10;
            chokeInp.currentFunds = 6'000'000;
            chokeInp.nextTurnIncome = 6'000'000;
            chokeInp.friendlyDirectCapital = 28'000'000;
            chokeInp.totalFriendlyCombatCapital = 28'000'000;
            chokeInp.friendlyCombatUnitCount = 4;
            chokeInp.friendlyScreenBodies = 4;
            chokeInp.friendlyIndirectCount = 0;
            chokeInp.enemyDirectCount = 2;
            chokeInp.grids.push_back(grid);
            chokeInp.enemies = {
                ProductionEnemyUnit{.tile = {6, 0}, .replacementCost = 16'000'000, .hp = static_cast<double>(UNIT_HP_STEPS),
                                    .movementPoints = 5, .maxRange = 1, .canMoveAndFire = true, .directAttackSlots = 1},
            };
            chokeInp.templates = {arty};
            chokeInp.sites = {
                UnifiedProductionSite{.tile = {0, 0}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}},
            };
            const std::array<TilePoint, 1> chokeSite{TilePoint{0, 0}};
            UnifiedProductionModel chokeScreened(chokeInp);
            const ProductionPlan chokePlan = chokeScreened.planBuilds(chokeSite, 6'000'000);
            chokeInp.friendlyIndirectCount = 1;
            UnifiedProductionModel chokeSaturated(chokeInp);
            const ProductionPlan saturatedPlan = chokeSaturated.planBuilds(chokeSite, 6'000'000);
            expect(chokePlan.orders.size() == 1 && chokePlan.todayUtility > saturatedPlan.todayUtility,
                   "screened chokepoint indirect test: values first indirect behind screen and curbs extra indirect spam");
        }

        // 29. Partial 10/20 captures finish rather than wait or hop, and Allied properties are never treated as enemy/unowned.
        {
            constexpr int CAP_W = 6;
            constexpr int CAP_H = 1;
            constexpr int HORIZON = 10;
            constexpr int CAP_PTS = 20;
            constexpr int CAP_RATE = 10;
            constexpr int INF_ID = 9100;
            constexpr MilliFunds INF_COST = 1'000'000;
            constexpr TilePoint ORIGIN_CITY{1, 0};
            constexpr TilePoint ADJ_CITY{2, 0};
            constexpr TilePoint ALLIED_CITY{4, 0};
            constexpr TilePoint ALLIED_FACTORY{5, 0};

            MobilityCostGrid grid(CAP_W, CAP_H);
            for (int x = 0; x < CAP_W; ++x)
                grid.setTileCost(x, 0, 1);
            auto localPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & local = *localPtr;
            local.width = CAP_W;
            local.height = CAP_H;
            local.grids.push_back(grid);

            CombatPawn infPawn;
            infPawn.present = true;
            infPawn.capper = true;
            infPawn.grid = 0;
            infPawn.travelGrid = 0;
            infPawn.movement = 3;
            infPawn.tile = ORIGIN_CITY;
            infPawn.engineUnitId = INF_ID;
            infPawn.replacementCost = INF_COST;
            infPawn.realHp = static_cast<double>(UNIT_HP_STEPS);
            local.units = {infPawn};

            auto makeWait = [&](TilePoint dest) {
                CandidateBundle b;
                b.bundle.unitId = 0;
                b.bundle.origin = ORIGIN_CITY;
                b.bundle.destination = dest;
                b.bundle.path = (dest == ORIGIN_CITY)
                    ? std::vector<TilePoint>{ORIGIN_CITY}
                    : std::vector<TilePoint>{ORIGIN_CITY, dest};
                b.valuation.valid = true;
                b.actor.hpSteps = UNIT_HP_STEPS;
                b.actor.replacementCost = INF_COST;
                auto tf = std::make_shared<ReplyTileFacts>();
                tf->target = dest;
                auto rf = std::make_shared<ReplyFacts>();
                rf->tile = tf;
                rf->actorRealHp = static_cast<double>(UNIT_HP_STEPS);
                b.replyFacts = rf;
                return b;
            };
            auto makeCap = [&](TilePoint dest, int turnsUntilOwned) {
                CandidateBundle b = makeWait(dest);
                CaptureFacts cf;
                cf.income = {UNIFIED_NEUTRAL_PROPERTY_INCOME, UNIFIED_NEUTRAL_PROPERTY_INCOME};
                cf.ownerBefore = OwnerSign::Neutral;
                cf.ownerAfter = OwnerSign::Ours;
                cf.turnsUntilOwned = turnsUntilOwned;
                b.bundle.components.push_back(captureComponent(cf));
                return b;
            };

            CandidateBundle cWait = makeWait(ORIGIN_CITY);
            CandidateBundle cFinish = makeCap(ORIGIN_CITY, 0);
            CandidateBundle cHop = makeCap(ADJ_CITY, 1);
            AssignmentInput input;
            input.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            input.unitLinks = {{INF_ID, ORIGIN_CITY}};
            input.actors = {{0, INF_ID, {cWait, cFinish, cHop}}};
            TurnPlan plan;
            const auto a0 = plan.addAction(plannedActionFrom(input.actionIds, input.unitLinks, INF_ID, cWait));
            plan.claimDestination(a0, ORIGIN_CITY);
            const auto order = plan.executionOrder().order;
            const std::vector<MasterActorSelection> selections{{INF_ID, a0, 0, MasterActorRole::Mutable, 0}};
            const auto built = buildMasterAssignmentProblem(input, {
                .sessionIdentity = 29,
                .selections = selections,
                .pIncumbentPlan = &plan,
                .incumbentExecutionOrder = order,
            });
            expect(built.valid() && built.problem.has_value(), "partial cap & allied test: problem builds cleanly");

            KnownUnit kInf;
            kInf.x = ORIGIN_CITY.x;
            kInf.y = ORIGIN_CITY.y;
            kInf.ownerId = 0;
            kInf.hpRounded = UNIT_HP_STEPS;
            kInf.movementPoints = 3;
            kInf.canCapture = true;
            kInf.capturePoints = 10;
            kInf.captureRate = CAP_RATE;
            const BattlefieldKnowledge knowledge = BattlefieldKnowledge::forTest(
                CAP_W, CAP_H, {kInf}, 0, {Relation::Own, Relation::Enemy, Relation::Allied});

            PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                .width = CAP_W,
                .horizon = HORIZON,
                .points = CAP_PTS,
                .rate = CAP_RATE,
                .movementPoints = 3,
                .rowX = ORIGIN_CITY.x,
                .carried = 10,
                .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                .columns = {
                    {.x = ORIGIN_CITY.x, .income = UNIFIED_NEUTRAL_PROPERTY_INCOME, .owner = OwnerSign::Neutral},
                    {.x = ADJ_CITY.x, .income = UNIFIED_NEUTRAL_PROPERTY_INCOME, .owner = OwnerSign::Neutral},
                },
            });
            std::vector<PropertyFacts> props{
                PropertyFacts{.x = ORIGIN_CITY.x, .y = 0, .ownerId = NO_OWNER, .visible = true, .baseIncome = 1000, .capturable = true},
                PropertyFacts{.x = ADJ_CITY.x, .y = 0, .ownerId = NO_OWNER, .visible = true, .baseIncome = 1000, .capturable = true},
                PropertyFacts{.x = ALLIED_CITY.x, .y = 0, .ownerId = 2, .visible = true, .baseIncome = 1000, .capturable = true},
                PropertyFacts{.x = ALLIED_FACTORY.x, .y = 0, .ownerId = 2, .visible = true, .baseIncome = 1000, .capturable = true, .canProduce = true},
            };
            const ReplyBoard board{.width = CAP_W, .height = CAP_H, .combat = localPtr};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            UnifiedTeamEvaluator allyCheck(
                *built.problem, knowledge, field, props, local, board, 1, work,
                [](const ReplyPassEvaluation &) {
                    return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                        {TerminalClass::Unresolved, 0, 0, 0}};
                },
                [](const ReplyPassEvaluation &) { return 0; });
            expect(allyCheck.testUnownedPropertyCount() == 2 && allyCheck.testEnemyFactoryCount() == 0,
                   "allied teammate test: allied cities and factories are excluded from unowned capture and enemy block targets");

            const std::vector<int> waitSeed{0};
            const auto capRes = optimizeUnifiedTeam(
                *built.problem, knowledge, field, props, local, board, waitSeed, {}, 1, work,
                [](const ReplyPassEvaluation &) {
                    return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                        {TerminalClass::Unresolved, 0, 0, 0}};
                },
                [](const ReplyPassEvaluation &) { return 0; },
                [](std::span<const int>) { return true; });
            expect(capRes.bestScore.valid && capRes.bestTeam.size() == 1 && capRes.bestTeam[0] == 1,
                   "partial cap retention test: finishes safe 10/20 capture instead of waiting or hopping to empty city");
        }

        // 30. Chokepoint Artillery vacates blind spot into firing ring for Tank MOVE_AND_FIRE,
        // and saturated production builds combat armor at cov=1.0 instead of hoarding + spamming Infantries.
        {
            constexpr int BR_W = 5;
            constexpr int BR_H = 1;
            constexpr int TANK_ID = 9300;
            constexpr int ARTY_ID = 9301;
            constexpr int ETANK_ID = 9400;
            constexpr MilliFunds TANK_COST = 7'000'000;
            constexpr MilliFunds ARTY_COST = 6'000'000;
            constexpr TilePoint TANK_ORIGIN{1, 0};
            constexpr TilePoint ARTY_ORIGIN{2, 0};
            constexpr TilePoint ETANK_ORIGIN{3, 0};
            constexpr TilePoint ARTY_RING{0, 0};

            MobilityCostGrid grid(BR_W, BR_H);
            for (int x = 0; x < BR_W; ++x)
                grid.setTileCost(x, 0, 1);
            auto localPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & local = *localPtr;
            local.width = BR_W;
            local.height = BR_H;
            local.grids.push_back(grid);

            CombatPawn tankPawn;
            tankPawn.present = true;
            tankPawn.grid = 0;
            tankPawn.travelGrid = 0;
            tankPawn.movement = 6;
            tankPawn.tile = TANK_ORIGIN;
            tankPawn.engineUnitId = TANK_ID;
            tankPawn.replacementCost = TANK_COST;
            tankPawn.realHp = static_cast<double>(UNIT_HP_STEPS);
            CombatPawn artyPawn;
            artyPawn.present = true;
            artyPawn.grid = 0;
            artyPawn.travelGrid = 0;
            artyPawn.movement = 5;
            artyPawn.tile = ARTY_ORIGIN;
            artyPawn.engineUnitId = ARTY_ID;
            artyPawn.replacementCost = ARTY_COST;
            artyPawn.realHp = static_cast<double>(UNIT_HP_STEPS);
            CombatPawn enemyPawn;
            enemyPawn.present = true;
            enemyPawn.enemy = true;
            enemyPawn.grid = 0;
            enemyPawn.travelGrid = 0;
            enemyPawn.movement = 6;
            enemyPawn.tile = ETANK_ORIGIN;
            enemyPawn.engineUnitId = ETANK_ID;
            enemyPawn.replacementCost = TANK_COST;
            enemyPawn.realHp = 5.0;
            local.units = {tankPawn, artyPawn, enemyPawn};
            local.weapon = [](int att, int def, int) -> double {
                if (att == 0 && def == 2) return 55.0;
                if (att == 2 && def == 1) return 75.0;
                return 0.0;
            };
            local.ownFire = [](int att, TilePoint, int def, double actorHp, double, std::array<int, 2>) -> OwnFireReport {
                if (att == 0 && def == 2)
                    return OwnFireReport{.damage = 55.0 * (actorHp / static_cast<double>(UNIT_HP_STEPS)),
                                         .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                if (att == 2 && def == 1)
                    return OwnFireReport{.damage = 75.0 * (actorHp / static_cast<double>(UNIT_HP_STEPS)),
                                         .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                return OwnFireReport{};
            };

            auto makePos = [&](int idx, TilePoint orig, TilePoint dest, MilliFunds cost, bool exposedToEnemy) {
                CandidateBundle b;
                b.bundle.unitId = idx;
                b.bundle.origin = orig;
                b.bundle.destination = dest;
                b.bundle.path = (orig == dest) ? std::vector<TilePoint>{orig} : std::vector<TilePoint>{orig, dest};
                b.valuation.valid = true;
                b.actor.hpSteps = UNIT_HP_STEPS;
                b.actor.replacementCost = cost;
                auto tf = std::make_shared<ReplyTileFacts>();
                tf->target = dest;
                auto rf = std::make_shared<ReplyFacts>();
                if (exposedToEnemy)
                {
                    tf->shooters = {ReplyShooterFacts{
                        .shooterIndex = 2, .tile = ETANK_ORIGIN,
                        .dayStartHpSteps = 5, .distance = 1, .live = true, .direct = true,
                        .firingTiles = {ARTY_ORIGIN}, .cost = TANK_COST}};
                    rf->shots = {ReplyShotBase{.rawBase = 37.5, .withAmmo = 37.5, .counterRawBase = 0.0}};
                }
                rf->tile = tf;
                rf->actorRealHp = static_cast<double>(UNIT_HP_STEPS);
                b.replyFacts = rf;
                return b;
            };
            CandidateBundle tankWait = makePos(0, TANK_ORIGIN, TANK_ORIGIN, TANK_COST, false);
            CandidateBundle tankFollowShot = makePos(0, TANK_ORIGIN, ARTY_ORIGIN, TANK_COST, false);
            {
                FireFacts ff;
                ff.targetUnitId = 2;
                ff.targetReplacementCost = TANK_COST;
                ff.targetHpSteps = 5;
                ff.targetRealHp = 5.0;
                ff.damageSteps = 5;
                ff.counterSteps = 0;
                ff.isolated = OwnFireReport{.damage = 55.0, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                tankFollowShot.bundle.components.push_back(fireComponent(ff));
            }
            CandidateBundle artyWait = makePos(1, ARTY_ORIGIN, ARTY_ORIGIN, ARTY_COST, true);
            CandidateBundle artyRing = makePos(1, ARTY_ORIGIN, ARTY_RING, ARTY_COST, false);

            AssignmentInput input;
            input.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            input.unitLinks = {{TANK_ID, TANK_ORIGIN}, {ARTY_ID, ARTY_ORIGIN}, {ETANK_ID, ETANK_ORIGIN}};
            input.actors = {
                {0, TANK_ID, {tankWait, tankFollowShot}},
                {1, ARTY_ID, {artyWait, artyRing}},
            };
            TurnPlan plan;
            const auto a0 = plan.addAction(plannedActionFrom(input.actionIds, input.unitLinks, TANK_ID, tankWait));
            const auto a1 = plan.addAction(plannedActionFrom(input.actionIds, input.unitLinks, ARTY_ID, artyWait));
            plan.claimDestination(a0, TANK_ORIGIN);
            plan.claimDestination(a1, ARTY_ORIGIN);
            const auto order = plan.executionOrder().order;
            const std::vector<MasterActorSelection> selections{
                {TANK_ID, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {ARTY_ID, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
            };
            const auto built = buildMasterAssignmentProblem(input, {
                .sessionIdentity = 30,
                .selections = selections,
                .pIncumbentPlan = &plan,
                .incumbentExecutionOrder = order,
            });
            expect(built.valid() && built.problem.has_value(), "chokepoint ring vacate test: problem builds cleanly");

            KnownUnit kTank;
            kTank.x = TANK_ORIGIN.x;
            kTank.ownerId = 0;
            kTank.hpRounded = UNIT_HP_STEPS;
            kTank.hasWeapons = true;
            kTank.canMoveAndFire = true;
            kTank.movementPoints = 6;
            KnownUnit kArty = kTank;
            kArty.x = ARTY_ORIGIN.x;
            kArty.minRange = 2;
            kArty.maxRange = 3;
            kArty.canMoveAndFire = false;
            kArty.movementPoints = 5;
            KnownUnit kEnemy = kTank;
            kEnemy.x = ETANK_ORIGIN.x;
            kEnemy.ownerId = 1;
            kEnemy.hpRounded = 5;
            const BattlefieldKnowledge knowledge = BattlefieldKnowledge::forTest(BR_W, BR_H, {kTank, kArty, kEnemy});
            PropertyStockField field;
            const ReplyBoard board{.width = BR_W, .height = BR_H, .combat = localPtr};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            const std::vector<int> startTeam{0, 0};
            const auto res = optimizeUnifiedTeam(
                *built.problem, knowledge, field, {}, local, board, startTeam, {}, 1, work,
                [](const ReplyPassEvaluation &) {
                    return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                        {TerminalClass::Unresolved, 0, 0, 0}};
                },
                [](const ReplyPassEvaluation &) { return 0; },
                [](std::span<const int>) { return true; });
            expect(res.bestScore.valid && res.bestTeam.size() == 2 && res.bestTeam[0] == 1 && res.bestTeam[1] == 1,
                   "chokepoint ring vacate test: Artillery vacates dist=1 blind spot to firing ring for Tank finisher");

            ProductionModelInput satInp;
            satInp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
            satInp.width = 8;
            satInp.height = 1;
            satInp.horizonTurns = 10;
            satInp.currentFunds = 20'000'000;
            satInp.nextTurnIncome = 10'000'000;
            satInp.friendlyDirectCapital = 7'000'000;
            satInp.totalFriendlyCombatCapital = 7'000'000;
            satInp.friendlyCombatUnitCount = 1;
            satInp.friendlyScreenBodies = 4;
            satInp.friendlyCapperCount = 6;
            MobilityCostGrid satGrid(8, 1);
            for (int x = 0; x < 8; ++x)
                satGrid.setTileCost(x, 0, 1);
            satInp.grids.push_back(satGrid);
            satInp.enemies = {
                ProductionEnemyUnit{.tile = {6, 0}, .replacementCost = 16'000'000, .hp = static_cast<double>(UNIT_HP_STEPS),
                                    .movementPoints = 5, .maxRange = 1, .canMoveAndFire = true, .initialFriendlyCoverage = 1.0},
            };
            satInp.properties = {
                ProductionCapturableProperty{.tile = {3, 0}, .income = 1'000'000, .owner = OwnerSign::Neutral, .claimedTurn = 3},
            };
            ProductionUnitTemplate infT;
            infT.unitId = QStringLiteral("INFANTRY");
            infT.cost = 1'000'000;
            infT.movementPoints = 3;
            infT.canCapture = true;
            infT.captureRate = UNIT_HP_STEPS;
            infT.hasWeapons = true;
            infT.gridId = 0;
            infT.baseDamageVsEnemy = {5.0};
            infT.returnDamageFromEnemy = {105.0};
            infT.enemyFirstStrikeVsMe = {105.0};
            infT.counterDamageWhenStruck = {5.0};
            ProductionUnitTemplate tankT;
            tankT.unitId = QStringLiteral("LIGHT_TANK");
            tankT.cost = 7'000'000;
            tankT.movementPoints = 6;
            tankT.hasWeapons = true;
            tankT.gridId = 0;
            tankT.baseDamageVsEnemy = {45.0};
            tankT.returnDamageFromEnemy = {25.0};
            tankT.enemyFirstStrikeVsMe = {55.0};
            tankT.counterDamageWhenStruck = {25.0};
            satInp.templates = {infT, tankT};
            satInp.sites = {
                UnifiedProductionSite{.tile = {0, 0}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1}},
            };
            const std::array<TilePoint, 1> satSite{TilePoint{0, 0}};
            UnifiedProductionModel satModel(satInp);
            const ProductionPlan satPlan = satModel.planBuilds(satSite, 20'000'000);
            expect(satPlan.orders.size() == 1 && satPlan.orders[0].unitId == QStringLiteral("LIGHT_TANK"),
                   "saturated capper & over-coverage test: builds Tank armor instead of hoarding funds + spamming 7th Infantry");
        }

        // 31. Pure Section 13 Formula v4.13 regressions: Border Skirmish Day 1 kill,
        // Amber Valley multi-wave production, and 10-turn forward board coverage.
        {
            // 31a. Border Skirmish Day 1: free lethal kill on 4-HP enemy Tank beats moving toward defender-covered distant City.
            {
                constexpr int BS_W = 14;
                constexpr int BS_H = 1;
                constexpr int BS_HORIZON = 10;
                constexpr int BS_CAP_PTS = 20;
                constexpr int BS_TANK_MOVE = 6;
                constexpr int BS_INF_MOVE = 3;
                constexpr int BS_CITY_INCOME_RAW = 1000;
                constexpr int BS_ETANK_HP = 4;
                constexpr int BS_FTANK_ID = 9500;
                constexpr int BS_ETANK_ID = 9501;
                constexpr int BS_EINF_ID = 9502;
                constexpr int BS_EDEF_ID = 9503;
                constexpr int BS_FTANK_KI = 0;
                constexpr int BS_ETANK_KI = 1;
                constexpr int BS_EINF_KI = 2;
                constexpr int BS_EDEF_KI = 3;
                constexpr MilliFunds BS_TANK_COST = 7'000'000;
                constexpr MilliFunds BS_INF_COST = 1'000'000;
                constexpr double BS_TANK_DMG = 55.0;
                constexpr TilePoint BS_FTANK_ORIGIN{1, 0};
                constexpr TilePoint BS_KILL_TILE{2, 0};
                constexpr TilePoint BS_ETANK_ORIGIN{3, 0};
                constexpr TilePoint BS_POS_TILE{6, 0};
                constexpr TilePoint BS_OWN_CITY{10, 0};
                constexpr TilePoint BS_EINF_ORIGIN{11, 0};
                constexpr TilePoint BS_EDEF_ORIGIN{12, 0};

                MobilityCostGrid grid(BS_W, BS_H);
                for (int x = 0; x < BS_W; ++x)
                    grid.setTileCost(x, 0, 1);
                auto localPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & local = *localPtr;
                local.width = BS_W;
                local.height = BS_H;
                local.grids.push_back(grid);

                auto makePawn = [&](int ki, bool enemy, TilePoint tile, int move, MilliFunds cost, double hp, bool capper) {
                    CombatPawn p;
                    p.present = true;
                    p.enemy = enemy;
                    p.capper = capper;
                    p.grid = 0;
                    p.travelGrid = 0;
                    p.movement = move;
                    p.tile = tile;
                    p.engineUnitId = BS_FTANK_ID + ki;
                    p.replacementCost = cost;
                    p.realHp = hp;
                    return p;
                };
                local.units = {
                    makePawn(BS_FTANK_KI, false, BS_FTANK_ORIGIN, BS_TANK_MOVE, BS_TANK_COST, static_cast<double>(UNIT_HP_STEPS), false),
                    makePawn(BS_ETANK_KI, true, BS_ETANK_ORIGIN, BS_TANK_MOVE, BS_TANK_COST, static_cast<double>(BS_ETANK_HP), false),
                    makePawn(BS_EINF_KI, true, BS_EINF_ORIGIN, BS_INF_MOVE, BS_INF_COST, static_cast<double>(UNIT_HP_STEPS), true),
                    makePawn(BS_EDEF_KI, true, BS_EDEF_ORIGIN, BS_TANK_MOVE, BS_TANK_COST, static_cast<double>(UNIT_HP_STEPS), false),
                };
                local.weapon = [](int att, int def, int) -> double {
                    if (att == BS_FTANK_KI && (def == BS_ETANK_KI || def == BS_EINF_KI || def == BS_EDEF_KI))
                        return BS_TANK_DMG;
                    if ((att == BS_EDEF_KI || att == BS_ETANK_KI) && def == BS_FTANK_KI)
                        return BS_TANK_DMG;
                    return 0.0;
                };
                local.ownFire = [](int att, TilePoint, int def, double actorHp, double, std::array<int, 2>) -> OwnFireReport {
                    if (att == BS_FTANK_KI && (def == BS_ETANK_KI || def == BS_EINF_KI || def == BS_EDEF_KI))
                        return OwnFireReport{.damage = BS_TANK_DMG * (actorHp / static_cast<double>(UNIT_HP_STEPS)),
                                             .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                    if (att == BS_EDEF_KI && def == BS_FTANK_KI)
                        return OwnFireReport{.damage = BS_TANK_DMG * (actorHp / static_cast<double>(UNIT_HP_STEPS)),
                                             .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                    return OwnFireReport{};
                };

                auto makeCand = [&](TilePoint dest) {
                    CandidateBundle b;
                    b.bundle.unitId = BS_FTANK_KI;
                    b.bundle.origin = BS_FTANK_ORIGIN;
                    b.bundle.destination = dest;
                    b.bundle.path = {BS_FTANK_ORIGIN, dest};
                    b.valuation.valid = true;
                    b.actor.hpSteps = UNIT_HP_STEPS;
                    b.actor.replacementCost = BS_TANK_COST;
                    auto tf = std::make_shared<ReplyTileFacts>();
                    tf->target = dest;
                    auto rf = std::make_shared<ReplyFacts>();
                    rf->tile = tf;
                    rf->actorRealHp = static_cast<double>(UNIT_HP_STEPS);
                    b.replyFacts = rf;
                    return b;
                };
                CandidateBundle killCand = makeCand(BS_KILL_TILE);
                {
                    FireFacts ff;
                    ff.targetUnitId = BS_ETANK_KI;
                    ff.targetReplacementCost = BS_TANK_COST;
                    ff.targetHpSteps = BS_ETANK_HP;
                    ff.targetRealHp = static_cast<double>(BS_ETANK_HP);
                    ff.damageSteps = BS_ETANK_HP;
                    ff.counterSteps = 0;
                    ff.isolated = OwnFireReport{.damage = BS_TANK_DMG, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                    killCand.bundle.components.push_back(fireComponent(ff));
                }
                CandidateBundle posCand = makeCand(BS_POS_TILE);

                AssignmentInput input;
                input.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                input.unitLinks = {
                    {BS_FTANK_ID, BS_FTANK_ORIGIN},
                    {BS_ETANK_ID, BS_ETANK_ORIGIN},
                    {BS_EINF_ID, BS_EINF_ORIGIN},
                    {BS_EDEF_ID, BS_EDEF_ORIGIN},
                };
                input.actors = {{BS_FTANK_KI, BS_FTANK_ID, {posCand, killCand}}};
                TurnPlan plan;
                const auto a0 = plan.addAction(plannedActionFrom(input.actionIds, input.unitLinks, BS_FTANK_ID, posCand));
                plan.claimDestination(a0, BS_POS_TILE);
                const auto order = plan.executionOrder().order;
                const std::vector<MasterActorSelection> selections{
                    {BS_FTANK_ID, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                };
                const auto built = buildMasterAssignmentProblem(input, {
                    .sessionIdentity = BS_FTANK_ID,
                    .selections = selections,
                    .pIncumbentPlan = &plan,
                    .incumbentExecutionOrder = order,
                });
                expect(built.valid() && built.problem.has_value(), "border skirmish day 1 test: problem builds cleanly");

                KnownUnit kFt;
                kFt.x = BS_FTANK_ORIGIN.x;
                kFt.ownerId = 0;
                kFt.hpRounded = UNIT_HP_STEPS;
                kFt.hasWeapons = true;
                kFt.canFire = true;
                kFt.canMoveAndFire = true;
                kFt.movementPoints = BS_TANK_MOVE;
                KnownUnit kEt = kFt;
                kEt.x = BS_ETANK_ORIGIN.x;
                kEt.ownerId = 1;
                kEt.hpRounded = BS_ETANK_HP;
                KnownUnit kEinf;
                kEinf.x = BS_EINF_ORIGIN.x;
                kEinf.ownerId = 1;
                kEinf.hpRounded = UNIT_HP_STEPS;
                kEinf.canCapture = true;
                kEinf.captureRate = UNIT_HP_STEPS;
                kEinf.movementPoints = BS_INF_MOVE;
                KnownUnit kEdef = kFt;
                kEdef.x = BS_EDEF_ORIGIN.x;
                kEdef.ownerId = 1;
                const BattlefieldKnowledge knowledge = BattlefieldKnowledge::forTest(BS_W, BS_H, {kFt, kEt, kEinf, kEdef});

                PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = BS_W,
                    .horizon = BS_HORIZON,
                    .points = BS_CAP_PTS,
                    .rate = UNIT_HP_STEPS,
                    .movementPoints = BS_INF_MOVE,
                    .rowX = BS_EINF_ORIGIN.x,
                    .carried = 0,
                    .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                    .columns = {{.x = BS_OWN_CITY.x, .income = UNIFIED_NEUTRAL_PROPERTY_INCOME, .owner = OwnerSign::Ours}},
                });
                const std::vector<PropertyFacts> props{
                    PropertyFacts{.x = BS_OWN_CITY.x, .y = 0, .ownerId = 0, .visible = true,
                                  .baseIncome = BS_CITY_INCOME_RAW, .capturable = true},
                };
                const ReplyBoard board{.width = BS_W, .height = BS_H, .combat = localPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                const std::vector<int> startTeam{0};
                const auto res = optimizeUnifiedTeam(
                    *built.problem, knowledge, field, props, local, board, startTeam, {}, 1, work,
                    [](const ReplyPassEvaluation &) {
                        return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                            {TerminalClass::Unresolved, 0, 0, 0}};
                    },
                    [](const ReplyPassEvaluation &) { return 0; },
                    [](std::span<const int>) { return true; });
                expect(res.bestScore.valid && res.bestTeam.size() == 1 && res.bestTeam[0] == 1,
                       "border skirmish day 1 test: lethal kill on 4-HP Tank beats chasing defender-covered distant City");
            }

            // 31b. Amber Valley production: Day 5 fills 3 Factories without premature Artillery;
            // Day 10 does not inflate Mech/Infantry screenGain from unowned Rockets and builds Tanks.
            {
                constexpr int AV_W = 12;
                constexpr int AV_H = 1;
                constexpr int AV_HORIZON = 10;
                constexpr int AV_INF_MOVE = 3;
                constexpr int AV_MECH_MOVE = 2;
                constexpr int AV_ARTY_MOVE = 5;
                constexpr int AV_TANK_MOVE = 6;
                constexpr int AV_ARTY_MIN_R = 2;
                constexpr int AV_ARTY_MAX_R = 3;
                constexpr int AV_ROCKET_MAX_R = 5;
                constexpr int AV_D5_CAPPERS = 4;
                constexpr int AV_D10_CAPPERS = 6;
                constexpr int AV_D10_COMBAT_COUNT = 3;
                constexpr int AV_D10_SCREEN_BODIES = 6;
                constexpr int AV_FACTORY_C_X = 2;
                constexpr int AV_CITY_A_X = 5;
                constexpr int AV_CITY_B_X = 6;
                constexpr int AV_ETANK_A_X = 9;
                constexpr int AV_ETANK_B_X = 10;
                constexpr int AV_HTANK_X = 11;
                constexpr int AV_MIN_TANKS_D10 = 2;
                constexpr int AV_TMPL_FOURTH = 3;
                constexpr MilliFunds AV_INF_COST = 1'000'000;
                constexpr MilliFunds AV_MECH_COST = 3'000'000;
                constexpr MilliFunds AV_ARTY_COST = 6'000'000;
                constexpr MilliFunds AV_TANK_COST = 7'000'000;
                constexpr MilliFunds AV_ROCKET_COST = 15'000'000;
                constexpr MilliFunds AV_HTANK_COST = 16'000'000;
                constexpr MilliFunds AV_D5_FUNDS = 12'000'000;
                constexpr MilliFunds AV_D5_INCOME = 8'000'000;
                constexpr MilliFunds AV_D10_FUNDS = 15'800'000;
                constexpr MilliFunds AV_D10_INCOME = 19'000'000;
                constexpr MilliFunds AV_D10_CAP = 21'000'000;
                constexpr double AV_HIGH_DMG = 55.0;
                constexpr double AV_MED_DMG = 45.0;
                constexpr double AV_LOW_DMG = 15.0;
                constexpr double AV_SCRATCH_DMG = 5.0;
                constexpr double AV_COUNTER_HIGH = 75.0;

                MobilityCostGrid avGrid(AV_W, AV_H);
                for (int x = 0; x < AV_W; ++x)
                    avGrid.setTileCost(x, 0, 1);

                ProductionUnitTemplate infT;
                infT.unitId = QStringLiteral("INFANTRY");
                infT.cost = AV_INF_COST;
                infT.movementPoints = AV_INF_MOVE;
                infT.canCapture = true;
                infT.captureRate = UNIT_HP_STEPS;
                infT.hasWeapons = true;
                infT.gridId = 0;
                infT.baseDamageVsEnemy = {AV_SCRATCH_DMG, AV_SCRATCH_DMG, AV_SCRATCH_DMG};
                infT.returnDamageFromEnemy = {AV_COUNTER_HIGH, AV_COUNTER_HIGH, AV_COUNTER_HIGH};
                infT.enemyFirstStrikeVsMe = {AV_COUNTER_HIGH, AV_COUNTER_HIGH, AV_COUNTER_HIGH};
                infT.counterDamageWhenStruck = {AV_SCRATCH_DMG, AV_SCRATCH_DMG, AV_SCRATCH_DMG};

                ProductionUnitTemplate mechT = infT;
                mechT.unitId = QStringLiteral("MECH");
                mechT.cost = AV_MECH_COST;
                mechT.movementPoints = AV_MECH_MOVE;
                mechT.baseDamageVsEnemy = {AV_HIGH_DMG, AV_HIGH_DMG, AV_LOW_DMG};
                mechT.counterDamageWhenStruck = {AV_MED_DMG, AV_MED_DMG, AV_LOW_DMG};

                ProductionUnitTemplate artyT;
                artyT.unitId = QStringLiteral("ARTILLERY");
                artyT.cost = AV_ARTY_COST;
                artyT.movementPoints = AV_ARTY_MOVE;
                artyT.minRange = AV_ARTY_MIN_R;
                artyT.maxRange = AV_ARTY_MAX_R;
                artyT.canMoveAndFire = false;
                artyT.hasWeapons = true;
                artyT.gridId = 0;
                artyT.baseDamageVsEnemy = {AV_HIGH_DMG, AV_HIGH_DMG};
                artyT.returnDamageFromEnemy = {0.0, 0.0};
                artyT.enemyFirstStrikeVsMe = {AV_COUNTER_HIGH, AV_COUNTER_HIGH};
                artyT.counterDamageWhenStruck = {0.0, 0.0};

                ProductionUnitTemplate tankT;
                tankT.unitId = QStringLiteral("LIGHT_TANK");
                tankT.cost = AV_TANK_COST;
                tankT.movementPoints = AV_TANK_MOVE;
                tankT.hasWeapons = true;
                tankT.gridId = 0;
                tankT.baseDamageVsEnemy = {AV_HIGH_DMG, AV_HIGH_DMG, AV_LOW_DMG};
                tankT.returnDamageFromEnemy = {AV_HIGH_DMG, AV_HIGH_DMG, AV_COUNTER_HIGH};
                tankT.enemyFirstStrikeVsMe = {AV_HIGH_DMG, AV_HIGH_DMG, AV_COUNTER_HIGH};
                tankT.counterDamageWhenStruck = {AV_HIGH_DMG, AV_HIGH_DMG, AV_LOW_DMG};

                ProductionUnitTemplate rocketT = artyT;
                rocketT.unitId = QStringLiteral("ROCKETS");
                rocketT.cost = AV_ROCKET_COST;
                rocketT.maxRange = AV_ROCKET_MAX_R;
                rocketT.baseDamageVsEnemy = {AV_COUNTER_HIGH, AV_COUNTER_HIGH, AV_HIGH_DMG};
                rocketT.returnDamageFromEnemy = {0.0, 0.0, 0.0};
                rocketT.enemyFirstStrikeVsMe = {AV_COUNTER_HIGH, AV_COUNTER_HIGH, AV_COUNTER_HIGH};
                rocketT.counterDamageWhenStruck = {0.0, 0.0, 0.0};

                const std::vector<int> siteTmpls{0, 1, 2, AV_TMPL_FOURTH};
                const std::array<TilePoint, AV_D10_COMBAT_COUNT> sites3{
                    TilePoint{0, 0}, TilePoint{1, 0}, TilePoint{AV_FACTORY_C_X, 0}};
                const std::vector<UnifiedProductionSite> openSites3{
                    UnifiedProductionSite{.tile = sites3[0], .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = siteTmpls},
                    UnifiedProductionSite{.tile = sites3[1], .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = siteTmpls},
                    UnifiedProductionSite{.tile = sites3[2], .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = siteTmpls},
                };

                ProductionModelInput d5Inp;
                d5Inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                d5Inp.width = AV_W;
                d5Inp.height = AV_H;
                d5Inp.horizonTurns = AV_HORIZON;
                d5Inp.currentFunds = AV_D5_FUNDS;
                d5Inp.nextTurnIncome = AV_D5_INCOME;
                d5Inp.friendlyDirectCapital = AV_TANK_COST;
                d5Inp.totalFriendlyCombatCapital = AV_TANK_COST;
                d5Inp.friendlyCombatUnitCount = 1;
                d5Inp.friendlyIndirectCount = 0;
                d5Inp.friendlyCapperCount = AV_D5_CAPPERS;
                d5Inp.grids.push_back(avGrid);
                d5Inp.enemies = {
                    ProductionEnemyUnit{.tile = {AV_ETANK_A_X, 0}, .replacementCost = AV_TANK_COST, .hp = static_cast<double>(UNIT_HP_STEPS),
                                        .movementPoints = AV_TANK_MOVE, .maxRange = 1, .canMoveAndFire = true},
                    ProductionEnemyUnit{.tile = {AV_ETANK_B_X, 0}, .replacementCost = AV_TANK_COST, .hp = static_cast<double>(UNIT_HP_STEPS),
                                        .movementPoints = AV_TANK_MOVE, .maxRange = 1, .canMoveAndFire = true},
                };
                d5Inp.properties = {
                    ProductionCapturableProperty{.tile = {AV_CITY_A_X, 0}, .income = AV_INF_COST, .owner = OwnerSign::Neutral, .claimedTurn = AV_HORIZON},
                    ProductionCapturableProperty{.tile = {AV_CITY_B_X, 0}, .income = AV_INF_COST, .owner = OwnerSign::Neutral, .claimedTurn = AV_HORIZON},
                };
                d5Inp.templates = {infT, mechT, artyT, tankT};
                d5Inp.sites = openSites3;
                UnifiedProductionModel d5Model(d5Inp);
                const ProductionPlan d5Plan = d5Model.planBuilds(sites3, AV_D5_FUNDS);
                const bool d5HasArty = std::ranges::any_of(d5Plan.orders, [](const ProductionBuildOrder & o) {
                    return o.unitId == QStringLiteral("ARTILLERY");
                });
                expect(d5Plan.orders.size() == AV_D10_COMBAT_COUNT && !d5HasArty,
                       "amber valley day 5 test: builds on all 3 Factories without premature mobile-enemy Artillery");

                ProductionModelInput d10Inp;
                d10Inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                d10Inp.width = AV_W;
                d10Inp.height = AV_H;
                d10Inp.horizonTurns = AV_HORIZON;
                d10Inp.currentFunds = AV_D10_FUNDS;
                d10Inp.nextTurnIncome = AV_D10_INCOME;
                d10Inp.friendlyDirectCapital = AV_D10_CAP;
                d10Inp.totalFriendlyCombatCapital = AV_D10_CAP;
                d10Inp.friendlyCombatUnitCount = AV_D10_COMBAT_COUNT;
                d10Inp.friendlyIndirectCount = 0;
                d10Inp.friendlyCapperCount = AV_D10_CAPPERS;
                d10Inp.friendlyScreenBodies = AV_D10_SCREEN_BODIES;
                d10Inp.grids.push_back(avGrid);
                d10Inp.enemies = {
                    ProductionEnemyUnit{.tile = {AV_ETANK_A_X, 0}, .replacementCost = AV_TANK_COST, .hp = static_cast<double>(UNIT_HP_STEPS),
                                        .movementPoints = AV_TANK_MOVE, .maxRange = 1, .canMoveAndFire = true},
                    ProductionEnemyUnit{.tile = {AV_ETANK_B_X, 0}, .replacementCost = AV_TANK_COST, .hp = static_cast<double>(UNIT_HP_STEPS),
                                        .movementPoints = AV_TANK_MOVE, .maxRange = 1, .canMoveAndFire = true},
                    ProductionEnemyUnit{.tile = {AV_HTANK_X, 0}, .replacementCost = AV_HTANK_COST, .hp = static_cast<double>(UNIT_HP_STEPS),
                                        .movementPoints = AV_ARTY_MOVE, .maxRange = 1, .canMoveAndFire = true},
                };
                d10Inp.properties = {
                    ProductionCapturableProperty{.tile = {AV_CITY_A_X, 0}, .income = AV_INF_COST, .owner = OwnerSign::Neutral, .claimedTurn = 2},
                };
                d10Inp.templates = {infT, mechT, tankT, rocketT};
                d10Inp.sites = openSites3;
                UnifiedProductionModel d10Model(d10Inp);
                const ProductionPlan d10Plan = d10Model.planBuilds(sites3, AV_D10_FUNDS);
                const int d10Tanks = static_cast<int>(std::ranges::count_if(d10Plan.orders, [](const ProductionBuildOrder & o) {
                    return o.unitId == QStringLiteral("LIGHT_TANK");
                }));
                expect(d10Tanks >= AV_MIN_TANKS_D10,
                       "amber valley day 10 test: Tank survives Pareto frontier without Mech/Infantry screenGain inflation from unowned Rockets");
            }

            // 31c. 10-turn computeForwardBoardCoverageValue (MilliFunds, gamma = 1):
            // advancing an out-of-range Tank closer to enemy armor strictly raises forwardCoverage and worstEconomicValue.
            {
                constexpr int FC_W = 20;
                constexpr int FC_H = 1;
                constexpr int FC_TANK_MOVE = 6;
                constexpr int FC_ADV_X = 6;
                constexpr int FC_ENEMY_X = 15;
                constexpr int FC_FTANK_ID = 9600;
                constexpr int FC_ETANK_ID = 9601;
                constexpr MilliFunds FC_TANK_COST = 7'000'000;
                constexpr double FC_TANK_DMG = 55.0;
                constexpr TilePoint FC_START{0, 0};
                constexpr TilePoint FC_ADV{FC_ADV_X, 0};
                constexpr TilePoint FC_ENEMY{FC_ENEMY_X, 0};

                MobilityCostGrid grid(FC_W, FC_H);
                for (int x = 0; x < FC_W; ++x)
                    grid.setTileCost(x, 0, 1);
                auto localPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & local = *localPtr;
                local.width = FC_W;
                local.height = FC_H;
                local.grids.push_back(grid);

                CombatPawn fPawn;
                fPawn.present = true;
                fPawn.grid = 0;
                fPawn.travelGrid = 0;
                fPawn.movement = FC_TANK_MOVE;
                fPawn.tile = FC_START;
                fPawn.engineUnitId = FC_FTANK_ID;
                fPawn.replacementCost = FC_TANK_COST;
                fPawn.realHp = static_cast<double>(UNIT_HP_STEPS);
                CombatPawn ePawn = fPawn;
                ePawn.enemy = true;
                ePawn.tile = FC_ENEMY;
                ePawn.engineUnitId = FC_ETANK_ID;
                local.units = {fPawn, ePawn};
                local.weapon = [](int att, int def, int) -> double {
                    return att != def ? FC_TANK_DMG : 0.0;
                };

                auto makeCand = [&](TilePoint dest) {
                    CandidateBundle b;
                    b.bundle.unitId = 0;
                    b.bundle.origin = FC_START;
                    b.bundle.destination = dest;
                    b.bundle.path = (dest == FC_START)
                        ? std::vector<TilePoint>{FC_START}
                        : std::vector<TilePoint>{FC_START, dest};
                    b.valuation.valid = true;
                    b.actor.hpSteps = UNIT_HP_STEPS;
                    b.actor.replacementCost = FC_TANK_COST;
                    auto tf = std::make_shared<ReplyTileFacts>();
                    tf->target = dest;
                    auto rf = std::make_shared<ReplyFacts>();
                    rf->tile = tf;
                    rf->actorRealHp = static_cast<double>(UNIT_HP_STEPS);
                    b.replyFacts = rf;
                    return b;
                };
                CandidateBundle waitCand = makeCand(FC_START);
                CandidateBundle advCand = makeCand(FC_ADV);

                AssignmentInput input;
                input.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                input.unitLinks = {{FC_FTANK_ID, FC_START}, {FC_ETANK_ID, FC_ENEMY}};
                input.actors = {{0, FC_FTANK_ID, {waitCand, advCand}}};
                TurnPlan plan;
                const auto a0 = plan.addAction(plannedActionFrom(input.actionIds, input.unitLinks, FC_FTANK_ID, waitCand));
                plan.claimDestination(a0, FC_START);
                const auto order = plan.executionOrder().order;
                const std::vector<MasterActorSelection> selections{
                    {FC_FTANK_ID, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                };
                const auto built = buildMasterAssignmentProblem(input, {
                    .sessionIdentity = FC_FTANK_ID,
                    .selections = selections,
                    .pIncumbentPlan = &plan,
                    .incumbentExecutionOrder = order,
                });
                expect(built.valid() && built.problem.has_value(), "forward board coverage test: problem builds cleanly");

                KnownUnit kF;
                kF.x = FC_START.x;
                kF.ownerId = 0;
                kF.hpRounded = UNIT_HP_STEPS;
                kF.hasWeapons = true;
                kF.canFire = true;
                kF.canMoveAndFire = true;
                kF.movementPoints = FC_TANK_MOVE;
                KnownUnit kE = kF;
                kE.x = FC_ENEMY.x;
                kE.ownerId = 1;
                const BattlefieldKnowledge knowledge = BattlefieldKnowledge::forTest(FC_W, FC_H, {kF, kE});
                PropertyStockField field;
                const ReplyBoard board{.width = FC_W, .height = FC_H, .combat = localPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                UnifiedTeamEvaluator eval(
                    *built.problem, knowledge, field, {}, local, board, 1, work,
                    [](const ReplyPassEvaluation &) {
                        return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                            {TerminalClass::Unresolved, 0, 0, 0}};
                    },
                    [](const ReplyPassEvaluation &) { return 0; });
                const std::vector<int> waitChoices{0};
                const std::vector<int> advChoices{1};
                const UnifiedTeamScore waitScore = eval.evaluate(waitChoices);
                const UnifiedTeamScore advScore = eval.evaluate(advChoices);
                expect(waitScore.valid && advScore.valid &&
                           advScore.forwardCoverage > waitScore.forwardCoverage &&
                           advScore.worstEconomicValue > waitScore.worstEconomicValue,
                       "forward board coverage test: advancing Tank lowers fireTurn and strictly raises forwardCoverage and worstEconomicValue");
            }
        }
    }
}
