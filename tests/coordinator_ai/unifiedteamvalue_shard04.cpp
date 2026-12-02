#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O0,no-var-tracking,no-var-tracking-assignments")
#endif
#include "tests/coordinator_ai/unifiedteamvalue_common.h"

namespace UnifiedTeamValueTests
{
    void runShard04(ExpectFn expect)
    {
        // 23. Mobile enemy blocking a follow-up lane can vacate even after shooting in greedy E0, and dynamic eval budget diminishes past 50 actors.
        {
            constexpr int VAC_W = 5;
            constexpr int VAC_H = 2;
            constexpr int FTANK_ID = 4100;
            constexpr int EINF_ID = 4200;
            constexpr int EHELI_ID = 4201;
            constexpr MilliFunds TANK_COST = 7'000'000;
            constexpr MilliFunds INF_COST = 1'000'000;
            constexpr MilliFunds HELI_COST = 9'000'000;

            MobilityCostGrid grid(VAC_W, VAC_H);
            for (int y = 0; y < VAC_H; ++y)
                for (int x = 0; x < VAC_W; ++x)
                    grid.setTileCost(x, y, 1);
            auto localPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & local = *localPtr;
            local.width = VAC_W;
            local.height = VAC_H;
            local.grids.push_back(grid);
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
            // Friendly Tank (1,0), Enemy Inf (2,0) with open neighbor (2,1), Enemy K-Heli (4,0) behind Enemy Inf.
            local.units = {
                makePawn(false, false, 6, {1, 0}, FTANK_ID, TANK_COST),
                makePawn(true, true, 3, {2, 0}, EINF_ID, INF_COST),
                makePawn(true, false, 6, {4, 0}, EHELI_ID, HELI_COST),
            };
            local.weapon = [](int att, int def, int) -> double {
                if (att == 2 && def == 0) return 65.0;
                return 0.0;
            };
            CandidateBundle waitFt;
            waitFt.bundle.unitId = 0;
            waitFt.bundle.origin = {1, 0};
            waitFt.bundle.destination = {1, 0};
            waitFt.bundle.path = {{1, 0}};
            waitFt.valuation.valid = true;
            waitFt.actor.hpSteps = UNIT_HP_STEPS;
            waitFt.actor.replacementCost = TANK_COST;

            AssignmentInput input;
            input.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            input.unitLinks = {{FTANK_ID, {1, 0}}, {EINF_ID, {2, 0}}, {EHELI_ID, {4, 0}}};
            input.actors = {{0, FTANK_ID, {waitFt}}};
            TurnPlan plan;
            const auto a0 = plan.addAction(plannedActionFrom(input.actionIds, input.unitLinks, FTANK_ID, waitFt));
            plan.claimDestination(a0, {1, 0});
            const auto order = plan.executionOrder().order;
            const std::vector<MasterActorSelection> selections{{FTANK_ID, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
            const auto built = buildMasterAssignmentProblem(input, {
                .sessionIdentity = 23,
                .selections = selections,
                .pIncumbentPlan = &plan,
                .incumbentExecutionOrder = order,
            });
            expect(built.valid() && built.problem.has_value(), "vacate self-block test: problem builds cleanly");
            KnownUnit kf;
            kf.x = 1;
            kf.y = 0;
            kf.ownerId = 0;
            kf.hpRounded = UNIT_HP_STEPS;
            kf.hasWeapons = true;
            kf.canMoveAndFire = false;
            KnownUnit ke1;
            ke1.x = 2;
            ke1.y = 0;
            ke1.ownerId = 1;
            ke1.hpRounded = UNIT_HP_STEPS;
            KnownUnit ke2 = ke1;
            ke2.x = 4;
            const BattlefieldKnowledge knowledge = BattlefieldKnowledge::forTest(VAC_W, VAC_H, {kf, ke1, ke2});
            PropertyStockField field;
            const ReplyBoard board{.width = VAC_W, .height = VAC_H, .combat = localPtr};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            UnifiedTeamEvaluator eval(
                *built.problem, knowledge, field, {}, local, board, 1, work,
                [](const ReplyPassEvaluation &) {
                    return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                        {TerminalClass::Unresolved, 0, 0, 0}};
                },
                [](const ReplyPassEvaluation &) { return 0; });

            ReplyPassEvaluation fakeE0 = evaluateReplyPassPlan(*built.problem, std::vector<int>{0}, board);
            ReplyPassShot e0Shot;
            e0Shot.shooterIndex = 1;
            e0Shot.targetCapital = 100'000;
            e0Shot.counterCapital = 0;
            fakeE0.shots.push_back(e0Shot);
            const MilliFunds vacateLoss = eval.testVacateRetaliationLoss(fakeE0);
            expect(vacateLoss > 4'000'000,
                   "vacate self-block test: mobile E0 shooter vacates lane for K-Heli instead of faking shield");
            expect(unifiedDynamicEvalBudget(10) < unifiedDynamicEvalBudget(50) &&
                       (unifiedDynamicEvalBudget(70) - unifiedDynamicEvalBudget(50)) <
                           (unifiedDynamicEvalBudget(50) - unifiedDynamicEvalBudget(30)),
                   "dynamic budget test: scales up with actor count and diminishes past 50 own actors");
        }

        // 24. Symmetric 1-turn trap pursuit (no 2x phantom move) and F1 retaliation readiness on E0 firing tiles.
        {
            constexpr int F1_W = 11;
            constexpr int F1_H = 1;
            constexpr int TANK_ID = 5100;
            constexpr int ENEO_ID = 5200;
            constexpr MilliFunds TANK_COST = 16'000'000;
            constexpr MilliFunds NEO_COST = 22'000'000;
            constexpr TilePoint TANK_ORIGIN{6, 0};
            constexpr TilePoint ENEO_ORIGIN{0, 0};
            constexpr TilePoint ENEO_FIRING_TILE{1, 0};

            MobilityCostGrid grid(F1_W, F1_H);
            for (int x = 0; x < F1_W; ++x)
                grid.setTileCost(x, 0, 1);
            auto localPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & local = *localPtr;
            local.width = F1_W;
            local.height = F1_H;
            local.grids.push_back(grid);
            CombatPawn heavyPawn;
            heavyPawn.present = true;
            heavyPawn.grid = 0;
            heavyPawn.travelGrid = 0;
            heavyPawn.movement = 5;
            heavyPawn.tile = TANK_ORIGIN;
            heavyPawn.engineUnitId = TANK_ID;
            heavyPawn.replacementCost = TANK_COST;
            heavyPawn.realHp = static_cast<double>(UNIT_HP_STEPS);
            CombatPawn neoPawn;
            neoPawn.present = true;
            neoPawn.enemy = true;
            neoPawn.grid = 0;
            neoPawn.travelGrid = 0;
            neoPawn.movement = 6;
            neoPawn.tile = ENEO_ORIGIN;
            neoPawn.engineUnitId = ENEO_ID;
            neoPawn.replacementCost = NEO_COST;
            neoPawn.realHp = 8.0;
            local.units = {heavyPawn, neoPawn};
            local.weapon = [](int att, int def, int) -> double {
                if (att == 0 && def == 1) return 55.0;
                if (att == 1 && def == 0) return 55.0;
                return 0.0;
            };
            CandidateBundle holdTank;
            holdTank.bundle.unitId = 0;
            holdTank.bundle.origin = TANK_ORIGIN;
            holdTank.bundle.destination = TANK_ORIGIN;
            holdTank.bundle.path = {TANK_ORIGIN};
            holdTank.valuation.valid = true;
            holdTank.actor.hpSteps = UNIT_HP_STEPS;
            holdTank.actor.replacementCost = TANK_COST;
            {
                auto tf = std::make_shared<ReplyTileFacts>();
                tf->target = TANK_ORIGIN;
                auto rf = std::make_shared<ReplyFacts>();
                rf->tile = tf;
                rf->actorRealHp = static_cast<double>(UNIT_HP_STEPS);
                holdTank.replyFacts = rf;
            }

            AssignmentInput input;
            input.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            input.unitLinks = {{TANK_ID, TANK_ORIGIN}, {ENEO_ID, ENEO_ORIGIN}};
            input.actors = {{0, TANK_ID, {holdTank}}};
            TurnPlan plan;
            const auto a0 = plan.addAction(plannedActionFrom(input.actionIds, input.unitLinks, TANK_ID, holdTank));
            plan.claimDestination(a0, TANK_ORIGIN);
            const auto order = plan.executionOrder().order;
            const std::vector<MasterActorSelection> selections{{TANK_ID, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
            const auto built = buildMasterAssignmentProblem(input, {
                .sessionIdentity = 24,
                .selections = selections,
                .pIncumbentPlan = &plan,
                .incumbentExecutionOrder = order,
            });
            expect(built.valid() && built.problem.has_value(), "f1 retaliation & trap test: problem builds cleanly");
            KnownUnit kf;
            kf.x = TANK_ORIGIN.x;
            kf.y = TANK_ORIGIN.y;
            kf.ownerId = 0;
            kf.hpRounded = UNIT_HP_STEPS;
            kf.hasWeapons = true;
            kf.canMoveAndFire = true;
            kf.movementPoints = 5;
            KnownUnit ke;
            ke.x = ENEO_ORIGIN.x;
            ke.y = ENEO_ORIGIN.y;
            ke.ownerId = 1;
            ke.hpRounded = 8;
            ke.hasWeapons = true;
            ke.canMoveAndFire = true;
            ke.movementPoints = 6;
            const BattlefieldKnowledge knowledge = BattlefieldKnowledge::forTest(F1_W, F1_H, {kf, ke});
            PropertyStockField field;
            const ReplyBoard board{.width = F1_W, .height = F1_H, .combat = localPtr};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            local.workLeft = &work;
            UnifiedTeamEvaluator eval(
                *built.problem, knowledge, field, {}, local, board, 1, work,
                [](const ReplyPassEvaluation &) {
                    return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                        {TerminalClass::Unresolved, 0, 0, 0}};
                },
                [](const ReplyPassEvaluation &) { return 0; });

            ReplyPassEvaluation evalAfterE0 = evaluateReplyPassPlan(*built.problem, std::vector<int>{0}, board);
            expect(!evalAfterE0.actors.empty(), "f1 retaliation & trap test: reply pass evaluates cleanly");
            evalAfterE0.actors[0].stepsAfterReply = 9;
            evalAfterE0.realAfterReply[0] = 9.0;
            // With symmetric 1-turn pursuit, Neotank (move 6 at (0,0), reach 7) cannot catch 5-move Tank escaping to (8..10,0).
            const MilliFunds symTrap = eval.testFollowupTrapLoss(evalAfterE0);
            expect(symTrap == 0, "symmetric trap loss test: 6-move pursuer gets 1 turn, not 2x phantom pursuit");

            evalAfterE0.actors[0].stepsAfterReply = UNIT_HP_STEPS;
            evalAfterE0.realAfterReply[0] = static_cast<double>(UNIT_HP_STEPS);
            ReplyPassShot neoShot;
            neoShot.shooterIndex = 1;
            neoShot.firingTile = ENEO_FIRING_TILE;
            evalAfterE0.shots.push_back(neoShot);
            const MilliFunds f1Credit = eval.testF1RetaliationValue(evalAfterE0);
            expect(f1Credit > 0, "f1 retaliation test: credits unthreatened Heavy Tank holding in range of E0 firing tile");
        }

        // 25. Doom prevention blocks safe-escape scratch suicides, true doom earns tempo over F0 counter-death,
        // and pure MilliFund repair operates smoothly across 1..9 HP on factory maps.
        {
            constexpr int DOOM_W = 8;
            constexpr int DOOM_H = 1;
            constexpr int INF_ID = 6100;
            constexpr int TANK_ID = 6101;
            constexpr int ENEMY_TANK_ID = 6200;
            constexpr MilliFunds INF_COST = 1'000'000;
            constexpr MilliFunds TANK_COST = 7'000'000;

            MobilityCostGrid grid(DOOM_W, DOOM_H);
            for (int x = 0; x < DOOM_W; ++x)
                grid.setTileCost(x, 0, 1);
            auto localPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & local = *localPtr;
            local.width = DOOM_W;
            local.height = DOOM_H;
            local.grids.push_back(grid);

            CombatPawn fInf;
            fInf.present = true;
            fInf.capper = true;
            fInf.grid = 0;
            fInf.travelGrid = 0;
            fInf.movement = 3;
            fInf.tile = {3, 0};
            fInf.engineUnitId = INF_ID;
            fInf.replacementCost = INF_COST;
            fInf.realHp = static_cast<double>(UNIT_HP_STEPS);

            CombatPawn fTank;
            fTank.present = true;
            fTank.grid = 0;
            fTank.travelGrid = 0;
            fTank.movement = 6;
            fTank.tile = {1, 0};
            fTank.engineUnitId = TANK_ID;
            fTank.replacementCost = TANK_COST;
            fTank.realHp = 7.0;

            CombatPawn eTank;
            eTank.present = true;
            eTank.enemy = true;
            eTank.grid = 0;
            eTank.travelGrid = 0;
            eTank.movement = 6;
            eTank.tile = {5, 0};
            eTank.engineUnitId = ENEMY_TANK_ID;
            eTank.replacementCost = TANK_COST;
            eTank.realHp = static_cast<double>(UNIT_HP_STEPS);

            local.units = {fInf, fTank, eTank};
            local.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) {
                return OwnFireReport{.damage = 8.0, .counter = 65.0, .weapon = 0, .counterWeapon = 0};
            };

            auto makeWait = [&](int unitIdx, int id, TilePoint origin, TilePoint dest, int hpSteps, MilliFunds cost) {
                CandidateBundle b;
                b.bundle.unitId = unitIdx;
                b.bundle.origin = origin;
                b.bundle.destination = dest;
                b.bundle.path = origin == dest ? std::vector<TilePoint>{origin} : std::vector<TilePoint>{origin, dest};
                b.valuation.valid = true;
                b.actor.hpSteps = hpSteps;
                b.actor.replacementCost = cost;
                auto tf = std::make_shared<ReplyTileFacts>();
                tf->target = dest;
                auto rf = std::make_shared<ReplyFacts>();
                rf->tile = tf;
                rf->actorRealHp = static_cast<double>(hpSteps);
                b.replyFacts = rf;
                (void)id;
                return b;
            };
            CandidateBundle safeInf = makeWait(0, INF_ID, {3, 0}, {0, 0}, UNIT_HP_STEPS, INF_COST);
            CandidateBundle scratchInf = makeWait(0, INF_ID, {3, 0}, {4, 0}, UNIT_HP_STEPS, INF_COST);
            {
                FireFacts ff;
                ff.targetUnitId = 2;
                ff.targetHpSteps = UNIT_HP_STEPS;
                ff.targetRealHp = static_cast<double>(UNIT_HP_STEPS);
                ff.targetReplacementCost = TANK_COST;
                ff.damageSteps = 1;
                ff.counterSteps = 7;
                ff.isolated = OwnFireReport{.damage = 8.0, .counter = 65.0, .weapon = 0, .counterWeapon = 0};
                scratchInf.bundle.components.push_back(fireComponent(ff));
            }
            CandidateBundle repairTank = makeWait(1, TANK_ID, {1, 0}, {2, 0}, 7, TANK_COST);
            CandidateBundle holdTank = makeWait(1, TANK_ID, {1, 0}, {1, 0}, 7, TANK_COST);

            AssignmentInput input;
            input.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            input.unitLinks = {{INF_ID, {3, 0}}, {TANK_ID, {1, 0}}, {ENEMY_TANK_ID, {5, 0}}};
            input.actors = {
                {0, INF_ID, {safeInf, scratchInf}},
                {1, TANK_ID, {holdTank, repairTank}},
            };
            TurnPlan plan;
            const auto a0 = plan.addAction(plannedActionFrom(input.actionIds, input.unitLinks, INF_ID, safeInf));
            const auto a1 = plan.addAction(plannedActionFrom(input.actionIds, input.unitLinks, TANK_ID, holdTank));
            plan.claimDestination(a0, {0, 0});
            plan.claimDestination(a1, {1, 0});
            const auto order = plan.executionOrder().order;
            const std::vector<MasterActorSelection> selections{
                {INF_ID, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {TANK_ID, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
            };
            const auto built = buildMasterAssignmentProblem(input, {
                .sessionIdentity = 25,
                .selections = selections,
                .pIncumbentPlan = &plan,
                .incumbentExecutionOrder = order,
            });
            expect(built.valid() && built.problem.has_value(), "doom & millifund repair test: problem builds cleanly");

            KnownUnit kInf;
            kInf.x = 3;
            kInf.y = 0;
            kInf.ownerId = 0;
            kInf.hpRounded = UNIT_HP_STEPS;
            kInf.hasWeapons = true;
            kInf.canMoveAndFire = true;
            kInf.movementPoints = 3;
            KnownUnit kTank = kInf;
            kTank.x = 1;
            kTank.hpRounded = 7;
            kTank.movementPoints = 6;
            KnownUnit kETank = kInf;
            kETank.x = 5;
            kETank.ownerId = 1;
            kETank.movementPoints = 6;
            const BattlefieldKnowledge knowledge = BattlefieldKnowledge::forTest(DOOM_W, DOOM_H, {kInf, kTank, kETank});
            std::vector<PropertyFacts> props{
                PropertyFacts{.x = 0, .y = 0, .ownerId = 0, .visible = true, .capturable = true, .canProduce = true},
                PropertyFacts{.x = 2, .y = 0, .ownerId = 0, .visible = true, .capturable = true, .canProduce = false},
            };
            PropertyStockField field;
            const ReplyBoard board{.width = DOOM_W, .height = DOOM_H, .combat = localPtr};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            local.workLeft = &work;
            UnifiedTeamEvaluator eval(
                *built.problem, knowledge, field, props, local, board, 1, work,
                [](const ReplyPassEvaluation &) {
                    return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                        {TerminalClass::Unresolved, 0, 0, 0}};
                },
                [](const ReplyPassEvaluation &) { return 0; });

            const ReplyPassEvaluation scratchEval = evaluateReplyPassPlan(*built.problem, std::vector<int>{1, 0}, board);
            const auto realized = eval.testUnifiedRealizedMaterial(scratchEval);
            expect(realized.has_value() && *realized < 0,
                   "doom prevention test: rejects safe-escape <1 HP scratch poke that cripples Infantry");
            // 7 HP Tank (> 5 HP!) still gets positive MilliFund repair gain on a factory map.
            const ReplyPassEvaluation waitEval = evaluateReplyPassPlan(*built.problem, std::vector<int>{0, 0}, board);
            const ReplyPassEvaluation tankCityEval = evaluateReplyPassPlan(*built.problem, std::vector<int>{0, 1}, board);
            expect(eval.testRepairValue(tankCityEval) > eval.testRepairValue(waitEval),
                   "millifund repair test: 7 HP unit on factory map earns smooth repair pull without <=5 HP cutoff");
        }

        // 26. Coordinated 2-unit E0 evacuation escapes double threat for 0 loss instead of Artillery meatshielding at point-blank.
        {
            constexpr int EVAC_W = 6;
            constexpr int EVAC_H = 1;
            constexpr int ARTY_ID = 7100;
            constexpr int FLAK_ID = 7101;
            constexpr int NEO_ID = 7200;
            constexpr MilliFunds ARTY_COST = 6'000'000;
            constexpr MilliFunds FLAK_COST = 8'000'000;
            constexpr MilliFunds NEO_COST = 22'000'000;

            MobilityCostGrid grid(EVAC_W, EVAC_H);
            for (int x = 0; x < EVAC_W; ++x)
                grid.setTileCost(x, 0, 1);
            auto localPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & local = *localPtr;
            local.width = EVAC_W;
            local.height = EVAC_H;
            local.grids.push_back(grid);

            CombatPawn artyPawn;
            artyPawn.present = true;
            artyPawn.grid = 0;
            artyPawn.travelGrid = 0;
            artyPawn.movement = 5;
            artyPawn.tile = {2, 0};
            artyPawn.engineUnitId = ARTY_ID;
            artyPawn.replacementCost = ARTY_COST;
            artyPawn.realHp = static_cast<double>(UNIT_HP_STEPS);

            CombatPawn flakPawn;
            flakPawn.present = true;
            flakPawn.grid = 0;
            flakPawn.travelGrid = 0;
            flakPawn.movement = 6;
            flakPawn.tile = {3, 0};
            flakPawn.engineUnitId = FLAK_ID;
            flakPawn.replacementCost = FLAK_COST;
            flakPawn.realHp = static_cast<double>(UNIT_HP_STEPS);

            CombatPawn neoPawn;
            neoPawn.present = true;
            neoPawn.enemy = true;
            neoPawn.grid = 0;
            neoPawn.travelGrid = 0;
            neoPawn.movement = 3;
            neoPawn.tile = {0, 0};
            neoPawn.engineUnitId = NEO_ID;
            neoPawn.replacementCost = NEO_COST;
            neoPawn.realHp = static_cast<double>(UNIT_HP_STEPS);

            local.units = {artyPawn, flakPawn, neoPawn};
            local.weapon = [](int att, int def, int) -> double {
                if (att == 2 && (def == 0 || def == 1)) return 105.0;
                return 0.0;
            };

            auto makeCand = [&](int idx, TilePoint orig, TilePoint dest, bool exposed) {
                CandidateBundle b;
                b.bundle.unitId = idx;
                b.bundle.origin = orig;
                b.bundle.destination = dest;
                b.bundle.path = orig == dest ? std::vector<TilePoint>{orig} : std::vector<TilePoint>{orig, dest};
                b.valuation.valid = true;
                b.actor.hpSteps = UNIT_HP_STEPS;
                b.actor.replacementCost = idx == 0 ? ARTY_COST : FLAK_COST;
                auto tf = std::make_shared<ReplyTileFacts>();
                tf->target = dest;
                auto rf = std::make_shared<ReplyFacts>();
                if (exposed)
                {
                    tf->shooters = {ReplyShooterFacts{
                        .shooterIndex = 2, .tile = {0, 0},
                        .dayStartHpSteps = UNIT_HP_STEPS, .distance = 1, .live = true, .direct = true,
                        .firingTiles = {dest == TilePoint{1, 0} ? TilePoint{0, 0} : TilePoint{dest.x - 1, 0}},
                        .cost = NEO_COST}};
                    rf->shots = {ReplyShotBase{.rawBase = 105.0, .withAmmo = 105.0, .counterRawBase = 5.0}};
                }
                rf->tile = tf;
                rf->actorRealHp = static_cast<double>(UNIT_HP_STEPS);
                b.replyFacts = rf;
                return b;
            };
            // Artillery can plug (1,0) [exposed], wait (2,0) [exposed], or retreat (4,0) [safe].
            // Flak can hold (3,0) [exposed, shielded only if (1,0) or (2,0) plugged] or retreat (5,0) [safe].
            CandidateBundle artyPlug = makeCand(0, {2, 0}, {1, 0}, true);
            CandidateBundle artyWait = makeCand(0, {2, 0}, {2, 0}, true);
            CandidateBundle artySafe = makeCand(0, {2, 0}, {4, 0}, false);
            CandidateBundle flakExposed = makeCand(1, {3, 0}, {3, 0}, true);
            CandidateBundle flakSafe = makeCand(1, {3, 0}, {5, 0}, false);

            AssignmentInput input;
            input.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            input.unitLinks = {{ARTY_ID, {2, 0}}, {FLAK_ID, {3, 0}}, {NEO_ID, {0, 0}}};
            input.actors = {
                {0, ARTY_ID, {artyPlug, artyWait, artySafe}},
                {1, FLAK_ID, {flakExposed, flakSafe}},
            };
            TurnPlan plan;
            const auto a0 = plan.addAction(plannedActionFrom(input.actionIds, input.unitLinks, ARTY_ID, artyPlug));
            const auto a1 = plan.addAction(plannedActionFrom(input.actionIds, input.unitLinks, FLAK_ID, flakExposed));
            plan.claimDestination(a0, {1, 0});
            plan.claimDestination(a1, {3, 0});
            const auto order = plan.executionOrder().order;
            const std::vector<MasterActorSelection> selections{
                {ARTY_ID, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {FLAK_ID, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
            };
            const auto built = buildMasterAssignmentProblem(input, {
                .sessionIdentity = 26,
                .selections = selections,
                .pIncumbentPlan = &plan,
                .incumbentExecutionOrder = order,
            });
            expect(built.valid() && built.problem.has_value(), "2-unit evacuation test: problem builds cleanly");

            KnownUnit ka;
            ka.x = 2;
            ka.y = 0;
            ka.ownerId = 0;
            ka.hpRounded = UNIT_HP_STEPS;
            ka.minRange = 2;
            ka.maxRange = 3;
            ka.hasWeapons = true;
            ka.movementPoints = 5;
            KnownUnit kf = ka;
            kf.x = 3;
            kf.minRange = 1;
            kf.maxRange = 1;
            kf.canMoveAndFire = true;
            kf.movementPoints = 6;
            KnownUnit kn = kf;
            kn.x = 0;
            kn.ownerId = 1;
            kn.movementPoints = 3;
            const BattlefieldKnowledge knowledge = BattlefieldKnowledge::forTest(EVAC_W, EVAC_H, {ka, kf, kn});
            PropertyStockField field;
            const ReplyBoard board{.width = EVAC_W, .height = EVAC_H, .combat = localPtr};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            const std::vector<int> startTeam{0, 0};
            const auto searchRes = optimizeUnifiedTeam(
                *built.problem, knowledge, field, {}, local, board, startTeam, {}, 1, work,
                [](const ReplyPassEvaluation &) {
                    return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                        {TerminalClass::Unresolved, 0, 0, 0}};
                },
                [](const ReplyPassEvaluation &) { return 0; },
                [](std::span<const int>) { return true; });
            expect(searchRes.bestScore.valid && searchRes.bestScore.realizedMaterial == 0,
                   "2-unit evacuation test: coordinated retreat saves both Artillery and Flak instead of meatshielding");
        }
    }
}
