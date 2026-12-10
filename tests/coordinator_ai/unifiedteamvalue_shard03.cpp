#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O0,no-var-tracking,no-var-tracking-assignments")
#endif
#include "tests/coordinator_ai/unifiedteamvalue_common.h"

namespace UnifiedTeamValueTests
{
    void runShard03(ExpectFn expect)
    {
        // 18. Breakable terrain: valuable Weld A (unlocking city + enemy) vs dead-end Weld B, 2-unit focus breach, and Artillery staging.
        {
            constexpr int BRK_W = 8;
            constexpr int BRK_H = 5;
            constexpr TilePoint WELD_A{3, 1};
            constexpr TilePoint WELD_B{3, 4};
            constexpr TilePoint CITY_TILE{6, 1};
            constexpr TilePoint ENEMY_TILE{7, 1};
            constexpr TilePoint ARTY_START{0, 3};
            constexpr TilePoint ARTY_STAGE{1, 1};
            constexpr std::int32_t TANK1_ID = 901;
            constexpr std::int32_t TANK2_ID = 902;
            constexpr std::int32_t ENEMY_ID = 903;
            constexpr std::int32_t ARTY_ID = 904;
            constexpr std::int32_t CAPPER_ID = 905;
            constexpr MilliFunds TANK_COST = 7'000'000;
            constexpr MilliFunds ARTY_COST = 6'000'000;
            constexpr MilliFunds INF_COST = 1'000'000;

            MobilityCostGrid grid(BRK_W, BRK_H);
            for (int y = 0; y < BRK_H; ++y)
                for (int x = 0; x < BRK_W; ++x)
                    grid.setTileCost(x, y, 1);
            // Impassable pipeline wall along x=3 except Breakable Weld A (3,1) and dead-end Weld B (3,4).
            for (int y = 0; y < BRK_H; ++y)
                grid.setTileCost(3, y, IMPASSABLE_COST);
            // Seal off dead-end behind Weld B at (3,4) so breaching Weld B unlocks nothing.
            grid.setTileCost(4, 3, IMPASSABLE_COST);
            grid.setTileCost(4, 4, IMPASSABLE_COST);

            auto localPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & local = *localPtr;
            local.width = BRK_W;
            local.height = BRK_H;
            local.grids.push_back(grid);
            local.breakableTerrains = {
                BreakableTerrainTile{WELD_A, UNIT_HP_STEPS, false, {WELD_A}},
                BreakableTerrainTile{WELD_B, UNIT_HP_STEPS, false, {WELD_B}},
            };
            auto makePawn = [](bool enemy, bool capper, int move, TilePoint tile, int id, MilliFunds cost) {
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
            // 0: Tank1, 1: Tank2, 2: Enemy Tank behind Weld A, 3: Backfield Artillery, 4: Friendly Infantry capper.
            local.units = {
                makePawn(false, false, 6, {2, 1}, TANK1_ID, TANK_COST),
                makePawn(false, false, 6, {1, 2}, TANK2_ID, TANK_COST),
                makePawn(true, false, 6, ENEMY_TILE, ENEMY_ID, TANK_COST),
                makePawn(false, false, 5, ARTY_START, ARTY_ID, ARTY_COST),
                makePawn(false, true, 3, {2, 0}, CAPPER_ID, INF_COST),
            };
            local.weapon = [](int att, int def, int) -> double {
                if ((att == 0 || att == 1 || att == 3) && def == 2) return 55.0;
                return 0.0;
            };
            local.envWeapon = [](int att, TilePoint) -> double {
                return (att == 0 || att == 1 || att == 3) ? 60.0 : 0.0;
            };
            local.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) {
                return OwnFireReport{};
            };

            const int weldAId = encodeTerrainTargetId(WELD_A);
            const int weldBId = encodeTerrainTargetId(WELD_B);

            auto makeWait = [](int ki, TilePoint orig, TilePoint dest, std::vector<TilePoint> path, MilliFunds cost) {
                CandidateBundle b;
                b.bundle.unitId = ki;
                b.bundle.origin = orig;
                b.bundle.destination = dest;
                b.bundle.path = std::move(path);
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
            auto makeTerrainFire = [](int ki, TilePoint orig, TilePoint dest, std::vector<TilePoint> path,
                                      int targetId, TilePoint targetTile) {
                CandidateBundle b;
                b.bundle.unitId = ki;
                b.bundle.origin = orig;
                b.bundle.destination = dest;
                b.bundle.path = std::move(path);
                FireFacts fire;
                fire.targetUnitId = targetId;
                fire.targetTile = targetTile;
                fire.targetReplacementCost = 0;
                fire.targetHpSteps = UNIT_HP_STEPS;
                fire.damageSteps = 6;
                fire.counterSteps = 0;
                fire.targetRealHp = static_cast<double>(UNIT_HP_STEPS);
                fire.isolated = OwnFireReport{60.0, -1.0, 0, -1};
                b.bundle.components.push_back(fireComponent(fire));
                b.valuation.valid = true;
                b.actor.hpSteps = UNIT_HP_STEPS;
                b.actor.replacementCost = TANK_COST;
                auto tf = std::make_shared<ReplyTileFacts>();
                tf->target = dest;
                auto rf = std::make_shared<ReplyFacts>();
                rf->tile = tf;
                rf->actorRealHp = UNIT_HP_STEPS;
                b.replyFacts = rf;
                return b;
            };

            const CandidateBundle t1Wait = makeWait(0, {2, 1}, {2, 1}, {{2, 1}}, TANK_COST);
            const CandidateBundle t1WeldA = makeTerrainFire(0, {2, 1}, {2, 1}, {{2, 1}}, weldAId, WELD_A);
            const CandidateBundle t1WeldB = makeTerrainFire(0, {2, 1}, {2, 4}, {{2, 1}, {2, 2}, {2, 3}, {2, 4}}, weldBId, WELD_B);
            const CandidateBundle t2Wait = makeWait(1, {1, 2}, {1, 2}, {{1, 2}}, TANK_COST);
            const CandidateBundle t2WeldAAlt = makeTerrainFire(1, {1, 2}, {3, 0}, {{1, 2}, {1, 1}, {2, 1}, {2, 0}, {3, 0}}, weldAId, WELD_A);

            AssignmentInput input;
            input.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            input.unitLinks = {{TANK1_ID, {2, 1}}, {TANK2_ID, {1, 2}}, {ENEMY_ID, ENEMY_TILE}, {ARTY_ID, ARTY_START}, {CAPPER_ID, {2, 0}}};
            input.actors = {
                {0, TANK1_ID, {t1Wait, t1WeldA, t1WeldB}},
                {1, TANK2_ID, {t2Wait, t2WeldAAlt}},
            };
            TurnPlan plan;
            const auto a0 = plan.addAction(plannedActionFrom(input.actionIds, input.unitLinks, TANK1_ID, t1Wait));
            const auto r0 = claimFor(plan, a0, t1Wait, std::nullopt);
            const auto a1 = plan.addAction(plannedActionFrom(input.actionIds, input.unitLinks, TANK2_ID, t2Wait));
            const auto r1 = claimFor(plan, a1, t2Wait, std::nullopt);
            const auto order = plan.executionOrder().order;
            const std::vector<MasterActorSelection> selections{
                {TANK1_ID, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {TANK2_ID, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
            };
            const auto built = buildMasterAssignmentProblem(input, {
                .sessionIdentity = 8,
                .selections = selections,
                .pIncumbentPlan = &plan,
                .incumbentExecutionOrder = order,
            });
            expect(r0 == ReservationResult::Granted && r1 == ReservationResult::Granted &&
                       built.valid() && built.problem.has_value(),
                   "breakable terrain test: problem builds cleanly");

            BattlefieldKnowledge knowledge;
            PropertyStockField field;
            const PropertyFacts blockedCity{
                .x = CITY_TILE.x,
                .y = CITY_TILE.y,
                .buildingId = QStringLiteral("CITY"),
                .ownerId = NO_OWNER,
                .visible = true,
                .baseIncome = 1000,
                .incomePerTurn = 1000,
                .capturable = true,
                .objective = ObjectiveKind::None,
            };
            std::vector<PropertyFacts> props{blockedCity};
            const ReplyBoard board{.width = BRK_W, .height = BRK_H, .combat = localPtr};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            local.workLeft = &work;
            UnifiedTeamEvaluator eval(
                *built.problem, knowledge, field, props, local, board, 1, work,
                [](const ReplyPassEvaluation &) {
                    return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                        {TerminalClass::Unresolved, 0, 0, 0}};
                },
                [](const ReplyPassEvaluation &) { return 0; });

            expect(eval.breakableTerrainStake(weldAId) > 0 && eval.breakableTerrainStake(weldBId) == 0,
                   "breakable terrain test: Weld A (unlocking enemy/city) has positive stake while dead-end Weld B has zero stake");
            expect(eval.testEnemyPathDistance(3, ARTY_STAGE) < eval.testEnemyPathDistance(3, ARTY_START),
                   "breakable terrain test: blocked Artillery routes toward reachable valuable Weld A instead of stalling");

            const std::vector<int> waitChoices{0, 0};
            const std::vector<int> oneHitChoices{1, 0};
            const std::vector<int> deadEndChoices{2, 0};
            const std::vector<int> focusBreachChoices{1, 1};
            const auto waitEval = evaluateReplyPassPlan(*built.problem, waitChoices, board);
            const auto oneHitEval = evaluateReplyPassPlan(*built.problem, oneHitChoices, board);
            const auto deadEndEval = evaluateReplyPassPlan(*built.problem, deadEndChoices, board);
            const auto focusBreachEval = evaluateReplyPassPlan(*built.problem, focusBreachChoices, board);
            const MilliFunds waitVal = eval.testBreakableTerrainValue(waitEval);
            const MilliFunds oneHitVal = eval.testBreakableTerrainValue(oneHitEval);
            const MilliFunds deadEndVal = eval.testBreakableTerrainValue(deadEndEval);
            const MilliFunds breachVal = eval.testBreakableTerrainValue(focusBreachEval);
            const bool weldDestroyedInTurn = std::ranges::any_of(focusBreachEval.actors, [](const ReplyPassActor & a) {
                return isTerrainTargetId(a.ownShot.target) && a.ownShot.targetAfter <= 0.0;
            });
            expect(waitEval.valued() && oneHitEval.valued() && deadEndEval.valued() && focusBreachEval.valued(),
                   "breakable terrain test: all breakable replay evaluations succeed");
            expect(focusBreachEval.actors.size() == 2 && weldDestroyedInTurn,
                   "breakable terrain test: 2-unit focus breach destroys Weld A in one turn");
            expect(breachVal > oneHitVal && oneHitVal > waitVal && waitVal == 0 && deadEndVal == 0,
                   "breakable terrain test: breach value strictly beats 1-hit, wait, and dead-end Weld B");
        }

        // 19. Active suicide neutral capture is blocked when uncovered defenders can break completion.
        {
            constexpr int CAP_W = 8;
            constexpr int CAP_H = 1;
            constexpr int INF_ID = 1100;
            constexpr int ENEMY_TANK_ID = 1200;
            constexpr MilliFunds INF_COST = 1'000'000;
            constexpr MilliFunds TANK_COST = 7'000'000;
            constexpr TilePoint INF_ORIGIN{2, 0};
            constexpr TilePoint SAFE_RETREAT{0, 0};
            constexpr TilePoint NEUTRAL_CITY{4, 0};
            constexpr TilePoint ENEMY_TANK_POS{6, 0};

            PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                .width = CAP_W,
                .horizon = 10,
                .points = 20,
                .rate = 10,
                .movementPoints = 3,
                .rowX = INF_ORIGIN.x,
                .carried = 0,
                .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                .columns = {
                    {.x = NEUTRAL_CITY.x, .income = 1'000'000, .owner = OwnerSign::Neutral},
                },
            });

            MobilityCostGrid grid(CAP_W, CAP_H);
            for (int x = 0; x < CAP_W; ++x)
                grid.setTileCost(x, 0, 1);
            auto localPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & local = *localPtr;
            local.width = CAP_W;
            local.height = CAP_H;
            local.grids.push_back(grid);
            CombatPawn friendlyInf;
            friendlyInf.present = true;
            friendlyInf.capper = true;
            friendlyInf.grid = 0;
            friendlyInf.travelGrid = 0;
            friendlyInf.movement = 3;
            friendlyInf.tile = INF_ORIGIN;
            friendlyInf.engineUnitId = INF_ID;
            friendlyInf.replacementCost = INF_COST;
            friendlyInf.realHp = static_cast<double>(UNIT_HP_STEPS);
            CombatPawn enemyTank;
            enemyTank.present = true;
            enemyTank.enemy = true;
            enemyTank.grid = 0;
            enemyTank.travelGrid = 0;
            enemyTank.movement = 3;
            enemyTank.tile = ENEMY_TANK_POS;
            enemyTank.engineUnitId = ENEMY_TANK_ID;
            enemyTank.replacementCost = TANK_COST;
            enemyTank.realHp = static_cast<double>(UNIT_HP_STEPS);
            local.units = {friendlyInf, enemyTank};
            local.weapon = [](int att, int def, int) -> double {
                if (att == 1 && def == 0) return 75.0;
                return 0.0;
            };
            local.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) {
                return OwnFireReport{};
            };

            auto makeWait = [&](TilePoint dest) {
                CandidateBundle b;
                b.bundle.unitId = 0;
                b.bundle.origin = INF_ORIGIN;
                b.bundle.destination = dest;
                b.bundle.path = dest == INF_ORIGIN ? std::vector<TilePoint>{INF_ORIGIN}
                                                   : std::vector<TilePoint>{INF_ORIGIN, {1, 0}, dest};
                b.valuation.valid = true;
                b.actor.hpSteps = UNIT_HP_STEPS;
                b.actor.replacementCost = INF_COST;
                auto tf = std::make_shared<ReplyTileFacts>();
                tf->target = dest;
                auto rf = std::make_shared<ReplyFacts>();
                rf->tile = tf;
                rf->actorRealHp = UNIT_HP_STEPS;
                b.replyFacts = rf;
                return b;
            };
            CandidateBundle suicideCap;
            suicideCap.bundle.unitId = 0;
            suicideCap.bundle.origin = INF_ORIGIN;
            suicideCap.bundle.destination = NEUTRAL_CITY;
            suicideCap.bundle.path = {INF_ORIGIN, {3, 0}, NEUTRAL_CITY};
            CaptureFacts capFacts;
            capFacts.income = {1'000'000, 1'000'000};
            capFacts.ownerBefore = OwnerSign::Neutral;
            capFacts.ownerAfter = OwnerSign::Ours;
            capFacts.turnsUntilOwned = 1;
            suicideCap.bundle.components.push_back(captureComponent(capFacts));
            suicideCap.valuation.valid = true;
            suicideCap.actor.hpSteps = UNIT_HP_STEPS;
            suicideCap.actor.replacementCost = INF_COST;
            {
                auto tf = std::make_shared<ReplyTileFacts>();
                tf->target = NEUTRAL_CITY;
                tf->shooters = {ReplyShooterFacts{
                    .shooterIndex = 1, .tile = ENEMY_TANK_POS,
                    .dayStartHpSteps = UNIT_HP_STEPS, .distance = 1, .live = true, .direct = true,
                    .firingTiles = {{5, 0}}, .cost = TANK_COST}};
                auto rf = std::make_shared<ReplyFacts>();
                rf->tile = tf;
                rf->actorRealHp = UNIT_HP_STEPS;
                rf->shots = {ReplyShotBase{.rawBase = 75.0, .withAmmo = 75.0, .counterRawBase = 5.0}};
                suicideCap.replyFacts = rf;
            }

            AssignmentInput input;
            input.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            input.unitLinks = {{INF_ID, INF_ORIGIN}, {ENEMY_TANK_ID, ENEMY_TANK_POS}};
            input.actors = {{0, INF_ID, {makeWait(SAFE_RETREAT), suicideCap}}};
            TurnPlan plan;
            const auto a0 = plan.addAction(plannedActionFrom(input.actionIds, input.unitLinks, INF_ID, input.actors[0].candidates[0]));
            const auto r0 = claimFor(plan, a0, input.actors[0].candidates[0], std::nullopt);
            const auto order = plan.executionOrder().order;
            const std::vector<MasterActorSelection> selections{{INF_ID, a0, 0, MasterActorRole::Mutable, 0}};
            const auto built = buildMasterAssignmentProblem(input, {
                .sessionIdentity = 19,
                .selections = selections,
                .pIncumbentPlan = &plan,
                .incumbentExecutionOrder = order,
            });
            expect(r0 == ReservationResult::Granted && built.valid() && built.problem.has_value(),
                   "suicide neutral cap test: problem builds cleanly");

            KnownUnit kInf;
            kInf.x = INF_ORIGIN.x;
            kInf.y = INF_ORIGIN.y;
            kInf.ownerId = 0;
            kInf.hpRounded = UNIT_HP_STEPS;
            kInf.movementPoints = 3;
            kInf.canCapture = true;
            kInf.captureRate = UNIT_HP_STEPS;
            KnownUnit kTank;
            kTank.x = ENEMY_TANK_POS.x;
            kTank.y = ENEMY_TANK_POS.y;
            kTank.ownerId = 1;
            kTank.hpRounded = UNIT_HP_STEPS;
            kTank.movementPoints = 3;
            kTank.hasWeapons = true;
            kTank.canFire = true;
            kTank.canMoveAndFire = true;
            const BattlefieldKnowledge knowledge = BattlefieldKnowledge::forTest(CAP_W, CAP_H, {kInf, kTank});
            const ReplyBoard board{.width = CAP_W, .height = CAP_H, .combat = localPtr};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            local.workLeft = &work;
            UnifiedTeamEvaluator eval(
                *built.problem, knowledge, field, {}, local, board, 1, work,
                [](const ReplyPassEvaluation &) {
                    return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                        {TerminalClass::Unresolved, 0, 0, 0}};
                },
                [](const ReplyPassEvaluation &) { return 0; });
            const auto waitEval = evaluateReplyPassPlan(*built.problem, std::vector<int>{0}, board);
            const auto capEval = evaluateReplyPassPlan(*built.problem, std::vector<int>{1}, board);
            const auto blockedWait = eval.testComputeBlockedStockNodes(waitEval);
            const auto blockedCap = eval.testComputeBlockedStockNodes(capEval);
            expect(waitEval.valued() && capEval.valued() &&
                       blockedWait.size() == 1 && blockedCap.size() == 1 &&
                       blockedWait[0] == 0 && blockedCap[0] == 1,
                   "suicide neutral cap test: active suicide neutral capture is marked blocked while safe retreat keeps stock open");
        }

        // 20. Melee fire ordering puts high damage-per-counter opener before squishy or suicidal finisher.
        {
            constexpr int FF_W = 5;
            constexpr int FF_H = 1;
            constexpr int TANK_ID = 2100;
            constexpr int INF_ID = 2101;
            constexpr int SUI_ID = 2102;
            constexpr int ENEMY_ID = 2500;
            constexpr MilliFunds TANK_COST = 7'000'000;
            constexpr MilliFunds INF_COST = 1'000'000;

            MobilityCostGrid grid(FF_W, FF_H);
            for (int x = 0; x < FF_W; ++x)
                grid.setTileCost(x, 0, 1);
            auto localPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & local = *localPtr;
            local.width = FF_W;
            local.height = FF_H;
            local.grids.push_back(grid);
            auto makePawn = [](bool enemy, TilePoint tile, int id, MilliFunds cost) {
                CombatPawn p;
                p.present = true;
                p.enemy = enemy;
                p.grid = 0;
                p.travelGrid = 0;
                p.movement = 6;
                p.tile = tile;
                p.engineUnitId = id;
                p.replacementCost = cost;
                p.realHp = static_cast<double>(UNIT_HP_STEPS);
                return p;
            };
            local.units = {
                makePawn(false, {0, 0}, TANK_ID, TANK_COST),
                makePawn(false, {1, 0}, INF_ID, INF_COST),
                makePawn(false, {3, 0}, SUI_ID, INF_COST),
                makePawn(true, {2, 0}, ENEMY_ID, TANK_COST),
            };
            auto makeWaitCand = [&](int ki, TilePoint dest, MilliFunds cost) {
                CandidateBundle b;
                b.bundle.unitId = ki;
                b.bundle.origin = dest;
                b.bundle.destination = dest;
                b.bundle.path = {dest};
                b.valuation.valid = true;
                b.actor.hpSteps = UNIT_HP_STEPS;
                b.actor.replacementCost = cost;
                return b;
            };
            auto makeFireCand = [&](int ki, TilePoint dest, int targetKi, std::int32_t dmgSteps,
                                    std::int32_t counterSteps, MilliFunds cost) {
                CandidateBundle b;
                b.bundle.unitId = ki;
                b.bundle.origin = dest;
                b.bundle.destination = dest;
                b.bundle.path = {dest};
                FireFacts fire;
                fire.targetUnitId = targetKi;
                fire.targetTile = {2, 0};
                fire.targetReplacementCost = TANK_COST;
                fire.targetHpSteps = UNIT_HP_STEPS;
                fire.damageSteps = dmgSteps;
                fire.counterSteps = counterSteps;
                fire.targetRealHp = static_cast<double>(UNIT_HP_STEPS);
                fire.isolated = OwnFireReport{static_cast<double>(dmgSteps * 10), static_cast<double>(counterSteps * 10), 0, -1};
                b.bundle.components.push_back(fireComponent(fire));
                b.valuation.valid = true;
                b.actor.hpSteps = UNIT_HP_STEPS;
                b.actor.replacementCost = cost;
                return b;
            };
            constexpr int ENEMY_KI = 3;
            AssignmentInput input;
            input.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            input.unitLinks = {{TANK_ID, {0, 0}}, {INF_ID, {1, 0}}, {SUI_ID, {3, 0}}, {ENEMY_ID, {2, 0}}};
            input.actors = {
                {0, TANK_ID, {makeWaitCand(0, {0, 0}, TANK_COST), makeFireCand(0, {0, 0}, ENEMY_KI, 7, 1, TANK_COST)}},
                {1, INF_ID, {makeWaitCand(1, {1, 0}, INF_COST), makeFireCand(1, {1, 0}, ENEMY_KI, 3, 5, INF_COST)}},
                {2, SUI_ID, {makeWaitCand(2, {3, 0}, INF_COST), makeFireCand(2, {3, 0}, ENEMY_KI, 5, 10, INF_COST)}},
            };
            TurnPlan plan;
            const auto a0 = plan.addAction(plannedActionFrom(input.actionIds, input.unitLinks, TANK_ID, input.actors[0].candidates[0]));
            const auto r0 = claimFor(plan, a0, input.actors[0].candidates[0], std::nullopt);
            const auto a1 = plan.addAction(plannedActionFrom(input.actionIds, input.unitLinks, INF_ID, input.actors[1].candidates[0]));
            const auto r1 = claimFor(plan, a1, input.actors[1].candidates[0], std::nullopt);
            const auto a2 = plan.addAction(plannedActionFrom(input.actionIds, input.unitLinks, SUI_ID, input.actors[2].candidates[0]));
            const auto r2 = claimFor(plan, a2, input.actors[2].candidates[0], std::nullopt);
            const auto order = plan.executionOrder().order;
            const std::vector<MasterActorSelection> selections{
                {TANK_ID, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {INF_ID, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {SUI_ID, a2, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
            };
            const auto built = buildMasterAssignmentProblem(input, {
                .sessionIdentity = 20,
                .selections = selections,
                .pIncumbentPlan = &plan,
                .incumbentExecutionOrder = order,
            });
            expect(r0 == ReservationResult::Granted && r1 == ReservationResult::Granted &&
                       r2 == ReservationResult::Granted && built.valid() && built.problem.has_value(),
                   "focus fire order test: problem builds cleanly");
            KnownUnit k0;
            k0.ownerId = 0;
            k0.hpRounded = UNIT_HP_STEPS;
            KnownUnit k1 = k0;
            KnownUnit k2 = k0;
            KnownUnit k3;
            k3.ownerId = 1;
            k3.hpRounded = UNIT_HP_STEPS;
            const BattlefieldKnowledge knowledge = BattlefieldKnowledge::forTest(FF_W, FF_H, {k0, k1, k2, k3});
            PropertyStockField field;
            const ReplyBoard board{.width = FF_W, .height = FF_H, .combat = localPtr};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            UnifiedTeamEvaluator eval(
                *built.problem, knowledge, field, {}, local, board, 1, work,
                [](const ReplyPassEvaluation &) {
                    return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                        {TerminalClass::Unresolved, 0, 0, 0}};
                },
                [](const ReplyPassEvaluation &) { return 0; });
            const auto orders = eval.buildDefaultFireOrders(std::vector<int>{1, 1, 1});
            expect(orders.size() == 2 &&
                       orders[0].first == TANK_ID && orders[0].second == INF_ID &&
                       orders[1].first == INF_ID && orders[1].second == SUI_ID,
                   "focus fire order test: orders heavy efficient Tank opener before squishy Inf and suicidal attacker last");
        }

        // 21. Indirect firing-ring & factory-unblock tie-breakers operate without negativeIndirectExposure penalty.
        {
            constexpr int IND_W = 12;
            constexpr int IND_H = 1;
            constexpr int ARTY_ID = 3100;
            constexpr int TANK_ID = 3101;
            constexpr int ENEMY_ID = 3200;
            constexpr MilliFunds ARTY_COST = 6'000'000;
            constexpr MilliFunds TANK_COST = 7'000'000;

            MobilityCostGrid grid(IND_W, IND_H);
            for (int x = 0; x < IND_W; ++x)
                grid.setTileCost(x, 0, 1);
            auto localPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & local = *localPtr;
            local.width = IND_W;
            local.height = IND_H;
            local.grids.push_back(grid);
            CombatPawn arty;
            arty.present = true;
            arty.grid = 0;
            arty.travelGrid = 0;
            arty.movement = 5;
            arty.tile = {3, 0};
            arty.engineUnitId = ARTY_ID;
            arty.replacementCost = ARTY_COST;
            arty.realHp = static_cast<double>(UNIT_HP_STEPS);
            CombatPawn tank;
            tank.present = true;
            tank.grid = 0;
            tank.travelGrid = 0;
            tank.movement = 6;
            tank.tile = {0, 0};
            tank.engineUnitId = TANK_ID;
            tank.replacementCost = TANK_COST;
            tank.realHp = static_cast<double>(UNIT_HP_STEPS);
            CombatPawn enemy;
            enemy.present = true;
            enemy.enemy = true;
            enemy.grid = 0;
            enemy.travelGrid = 0;
            enemy.movement = 6;
            enemy.tile = {10, 0};
            enemy.engineUnitId = ENEMY_ID;
            enemy.replacementCost = TANK_COST;
            enemy.realHp = static_cast<double>(UNIT_HP_STEPS);
            local.units = {arty, tank, enemy};

            auto makePos = [&](int ki, TilePoint orig, TilePoint dest, MilliFunds cost, bool markShooter) {
                CandidateBundle b;
                b.bundle.unitId = ki;
                b.bundle.origin = orig;
                b.bundle.destination = dest;
                b.bundle.path = {orig, dest};
                b.valuation.valid = true;
                b.actor.hpSteps = UNIT_HP_STEPS;
                b.actor.replacementCost = cost;
                auto tf = std::make_shared<ReplyTileFacts>();
                tf->target = dest;
                if (markShooter)
                    tf->shooters = {ReplyShooterFacts{
                        .shooterIndex = 2, .tile = {10, 0},
                        .dayStartHpSteps = UNIT_HP_STEPS, .distance = 3, .live = true, .direct = true}};
                auto rf = std::make_shared<ReplyFacts>();
                rf->tile = tf;
                rf->actorRealHp = UNIT_HP_STEPS;
                b.replyFacts = rf;
                return b;
            };
            AssignmentInput input;
            input.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            input.unitLinks = {{ARTY_ID, {3, 0}}, {TANK_ID, {0, 0}}, {ENEMY_ID, {10, 0}}};
            input.actors = {
                {0, ARTY_ID, {makePos(0, {3, 0}, {3, 0}, ARTY_COST, false), makePos(0, {3, 0}, {7, 0}, ARTY_COST, true)}},
                {1, TANK_ID, {makePos(1, {0, 0}, {0, 0}, TANK_COST, false), makePos(1, {0, 0}, {1, 0}, TANK_COST, false)}},
            };
            TurnPlan plan;
            const auto a0 = plan.addAction(plannedActionFrom(input.actionIds, input.unitLinks, ARTY_ID, input.actors[0].candidates[0]));
            const auto a1 = plan.addAction(plannedActionFrom(input.actionIds, input.unitLinks, TANK_ID, input.actors[1].candidates[0]));
            plan.claimDestination(a0, {3, 0});
            plan.claimDestination(a1, {0, 0});
            const auto order = plan.executionOrder().order;
            const std::vector<MasterActorSelection> selections{
                {ARTY_ID, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {TANK_ID, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
            };
            const auto built = buildMasterAssignmentProblem(input, {
                .sessionIdentity = 21,
                .selections = selections,
                .pIncumbentPlan = &plan,
                .incumbentExecutionOrder = order,
            });
            expect(built.valid() && built.problem.has_value(), "tie-breaker test: problem builds cleanly");
            KnownUnit kArty;
            kArty.x = 3;
            kArty.y = 0;
            kArty.ownerId = 0;
            kArty.hpRounded = UNIT_HP_STEPS;
            kArty.movementPoints = 5;
            kArty.minRange = 2;
            kArty.maxRange = 3;
            KnownUnit kTank;
            kTank.x = 0;
            kTank.y = 0;
            kTank.ownerId = 0;
            kTank.hpRounded = UNIT_HP_STEPS;
            kTank.movementPoints = 6;
            KnownUnit kEnemy;
            kEnemy.x = 10;
            kEnemy.y = 0;
            kEnemy.ownerId = 1;
            kEnemy.hpRounded = UNIT_HP_STEPS;
            kEnemy.movementPoints = 6;
            const BattlefieldKnowledge knowledge = BattlefieldKnowledge::forTest(IND_W, IND_H, {kArty, kTank, kEnemy});
            PropertyFacts ownFactory;
            ownFactory.x = 0;
            ownFactory.y = 0;
            ownFactory.ownerId = 0;
            ownFactory.visible = true;
            ownFactory.canProduce = true;
            ownFactory.buildingId = QStringLiteral("FACTORY");
            std::vector<PropertyFacts> props{ownFactory};
            PropertyStockField field;
            const ReplyBoard board{.width = IND_W, .height = IND_H, .combat = localPtr};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            UnifiedTeamEvaluator eval(
                *built.problem, knowledge, field, props, local, board, 1, work,
                [](const ReplyPassEvaluation &) {
                    return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                        {TerminalClass::Unresolved, 0, 0, 0}};
                },
                [](const ReplyPassEvaluation &) { return 0; });
            const std::int64_t rearBlocked = eval.testComputeGeodesicProgress(std::vector<int>{0, 0});
            const std::int64_t ringUnblocked = eval.testComputeGeodesicProgress(std::vector<int>{1, 1});
            expect(ringUnblocked > rearBlocked,
                   "indirect & geodesic tie-breaker test: advancing to firing ring and clearing factory improves geodesicProgress");

            // River/mountain impassable barrier: an enemy blocked across a chasm never triggers adjacent blind-spot panic.
            MobilityCostGrid chasmGrid(IND_W, IND_H);
            for (int x = 0; x < IND_W; ++x)
            {
                if (x != 9)
                    chasmGrid.setTileCost(x, 0, 1);
            }
            auto chasmLocalPtr = std::make_shared<CombatTerrain>(local);
            chasmLocalPtr->grids[0] = chasmGrid;
            const ReplyBoard chasmBoard{.width = IND_W, .height = IND_H, .combat = chasmLocalPtr};
            std::int64_t chasmWork = UNIFIED_SEARCH_WORK_BUDGET;
            chasmLocalPtr->workLeft = &chasmWork;
            UnifiedTeamEvaluator chasmEval(
                *built.problem, knowledge, field, props, *chasmLocalPtr, chasmBoard, 1, chasmWork,
                [](const ReplyPassEvaluation &) {
                    return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                        {TerminalClass::Unresolved, 0, 0, 0}};
                },
                [](const ReplyPassEvaluation &) { return 0; });
            // Artillery at (8,0) next to impassable chasm tile (9,0) with enemy Tank at (10,0) has manhattan=2 and reachable blind spot check:
            // At (8,0) next to Tank at (10,0) separated by impassable (9,0), enemy cannot traverse chasm onto (8,0) blind spot.
            expect(!chasmEval.testIsJammedInReachableBlindSpot(0, {8, 0}, 3),
                   "indirect blind-spot test: impassable chasm prevents false blind-spot jamming panic");
        }

        // 22. Multi-base production spends treasury across all affordable open factories instead of skipping bases.
        {
            ProductionModelInput prodIn;
            prodIn.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
            prodIn.width = 10;
            prodIn.height = 3;
            prodIn.horizonTurns = 6;
            prodIn.currentFunds = 8'000'000;
            prodIn.nextTurnIncome = 2'000'000;
            MobilityCostGrid grid(prodIn.width, prodIn.height);
            for (int y = 0; y < prodIn.height; ++y)
                for (int x = 0; x < prodIn.width; ++x)
                    grid.setTileCost(x, y, 1);
            prodIn.grids.push_back(grid);

            ProductionUnitTemplate infTmpl;
            infTmpl.unitId = QStringLiteral("INFANTRY");
            infTmpl.cost = 1'000'000;
            infTmpl.movementPoints = 3;
            infTmpl.gridId = 0;
            infTmpl.canCapture = true;
            infTmpl.captureRate = UNIT_HP_STEPS;
            infTmpl.hasWeapons = true;
            infTmpl.baseDamageVsEnemy = {5.0};
            infTmpl.returnDamageFromEnemy = {75.0};
            infTmpl.enemyFirstStrikeVsMe = {75.0};
            infTmpl.counterDamageWhenStruck = {5.0};

            ProductionUnitTemplate tankTmpl;
            tankTmpl.unitId = QStringLiteral("LIGHT_TANK");
            tankTmpl.cost = 7'000'000;
            tankTmpl.movementPoints = 6;
            tankTmpl.gridId = 0;
            tankTmpl.canMoveAndFire = true;
            tankTmpl.maxRange = 1;
            tankTmpl.hasWeapons = true;
            tankTmpl.baseDamageVsEnemy = {55.0};
            tankTmpl.returnDamageFromEnemy = {55.0};
            tankTmpl.enemyFirstStrikeVsMe = {55.0};
            tankTmpl.counterDamageWhenStruck = {55.0};

            prodIn.templates = {infTmpl, tankTmpl};
            prodIn.sites = {
                UnifiedProductionSite{.tile = {0, 1}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1}},
                UnifiedProductionSite{.tile = {1, 1}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1}},
            };
            prodIn.properties = {
                ProductionCapturableProperty{.tile = {5, 1}, .income = 1'000'000, .owner = OwnerSign::Neutral, .claimedTurn = 6},
                ProductionCapturableProperty{.tile = {9, 1}, .income = 1'000'000, .owner = OwnerSign::Enemy, .claimedTurn = 6},
            };
            prodIn.enemies = {
                ProductionEnemyUnit{.tile = {7, 1}, .replacementCost = 7'000'000, .hp = static_cast<double>(UNIT_HP_STEPS), .movementPoints = 6, .maxRange = 1, .canMoveAndFire = true},
            };

            UnifiedProductionModel prodModel(std::move(prodIn));
            const std::array<TilePoint, 2> openSites{TilePoint{0, 1}, TilePoint{1, 1}};
            const ProductionPlan plan = prodModel.planBuilds(openSites, 8'000'000);
            expect(plan.orders.size() == 2,
                   "multi-base production test: uses both affordable factories (never skips second base to hoard)");
        }
    }
}
