#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O0,no-var-tracking,no-var-tracking-assignments")
#endif
#include "tests/coordinator_ai/v422regression_common.h"

namespace V422RegressionTests
{
    void runShard04(ExpectFn expect)
    {
        constexpr int CAP_MOVE = 3;
        constexpr int MECH_MOVE = 2;
        constexpr int ARTY_MOVE = 5;
        constexpr int TANK_MOVE = 6;
        constexpr int ARTY_MIN_R = 2;
        constexpr int ARTY_MAX_R = 3;
        constexpr MilliFunds INF_COST = 1'000'000;
        constexpr MilliFunds MECH_COST = 3'000'000;
        constexpr MilliFunds ARTY_COST = 6'000'000;
        constexpr MilliFunds TANK_COST = 7'000'000;
        constexpr MilliFunds MD_COST = 16'000'000;
        constexpr double FULL_HP = 10.0;
        constexpr double TANK_VS_INF = 75.0;
        constexpr double TANK_VS_TANK = 55.0;
        constexpr double TANK_VS_MD = 15.0;
        constexpr double MD_VS_TANK = 85.0;
        constexpr double INF_VS_TANK = 5.0;
        constexpr double ARTY_VS_TANK = 70.0;
        constexpr double TANK_VS_ARTY = 70.0;
        constexpr double LETHAL_DMG = 105.0;

        const auto dummyHq = [](const ReplyPassEvaluation &) {
            return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                {TerminalClass::Unresolved, 0, 0, 0}};
        };
        const auto dummySlots = [](const ReplyPassEvaluation &) { return 0; };
        const auto allowAll = [](std::span<const int>) { return true; };

        // 12c. Combined transport + cargo E0 death loss & same-domain indirect screening.
        {
            constexpr int DC_W = 10;
            constexpr int DC_H = 5;
            constexpr int ROW_Y = 2;
            constexpr int SESS_DC = 9433;
            constexpr int ID_LANDER = 43301;
            constexpr int ID_ESUB = 43302;
            constexpr int LANDER_MOVE = 6;
            constexpr int SUB_MOVE = 5;
            constexpr int UNIT_TYPE_NAVAL = 16;
            constexpr MilliFunds LANDER_COST = 12'000'000;
            constexpr MilliFunds CARGO_COST = 2'000'000;
            constexpr MilliFunds SUB_COST = 20'000'000;
            constexpr TilePoint LANDER_POS{3, ROW_Y};
            constexpr TilePoint ESUB_POS{4, ROW_Y};

            MobilityCostGrid seaGrid(DC_W, DC_H);
            for (int y = 0; y < DC_H; ++y)
                for (int x = 0; x < DC_W; ++x)
                    seaGrid.setTileCost(x, y, 1);

            const auto evalDeathLoss = [&](MilliFunds cargoCost) -> MilliFunds {
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = DC_W;
                loc.height = DC_H;
                loc.grids.push_back(seaGrid);
                CombatPawn pLander = makePawn(ID_LANDER, LANDER_POS, LANDER_MOVE, LANDER_COST, false);
                pLander.unitType = UNIT_TYPE_NAVAL;
                pLander.loadedCargoCost = cargoCost;
                pLander.loadedUnitCount = cargoCost > 0 ? 2 : 0;
                CombatPawn pSub = makePawn(ID_ESUB, ESUB_POS, SUB_MOVE, SUB_COST, true);
                pSub.unitType = UNIT_TYPE_NAVAL;
                loc.units = {pLander, pSub};
                loc.weapon = [](int att, int def, int dist) -> double {
                    return (att == 1 && def == 0 && dist == 1) ? LETHAL_DMG : 0.0;
                };
                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(DC_W, DC_H, {
                    makeKnownUnit(LANDER_POS, 0, LANDER_MOVE, 0, 0, false, false),
                    makeKnownUnit(ESUB_POS, 1, SUB_MOVE, 1, 1, true, true),
                });
                CandidateBundle waitExposed = makePosBundle(0, LANDER_POS, LANDER_POS, LANDER_COST, FULL_HP, -LANDER_COST, {});
                auto tf = std::make_shared<ReplyTileFacts>();
                tf->target = LANDER_POS;
                ReplyShooterFacts sh;
                sh.slot = 0;
                sh.shooterIndex = 1;
                sh.tile = ESUB_POS;
                sh.dayStartHpSteps = UNIT_HP_STEPS;
                sh.distance = 1;
                sh.live = true;
                sh.direct = true;
                sh.firingTiles = {ESUB_POS};
                sh.cost = SUB_COST;
                tf->shooters.push_back(sh);
                auto rf = std::make_shared<ReplyFacts>();
                rf->tile = tf;
                rf->actorRealHp = FULL_HP;
                rf->shots.push_back(ReplyShotBase{.rawBase = LETHAL_DMG, .withAmmo = LETHAL_DMG});
                waitExposed.replyFacts = rf;
                std::vector<CandidateBundle> cands{waitExposed};
                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{ID_LANDER, LANDER_POS}, {ID_ESUB, ESUB_POS}};
                in.actors = {{0, ID_LANDER, cands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_LANDER, cands[0]));
                tp.claimDestination(a0, LANDER_POS);
                const std::vector<MasterActorSelection> sel{{ID_LANDER, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
                const auto ord = tp.executionOrder().order;
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = SESS_DC, .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                });
                const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = DC_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                    .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                    .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                });
                const ReplyBoard board{.width = DC_W, .height = DC_H, .combat = locPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                loc.workLeft = &work;
                UnifiedTeamEvaluator eval(*built.problem, know, field, {}, loc, board, 1, work, dummyHq, dummySlots);
                return eval.evaluate(std::array<int, 1>{0}).realizedMaterial;
            };
            const MilliFunds emptyMat = evalDeathLoss(0);
            const MilliFunds loadedMat = evalDeathLoss(CARGO_COST);
            expect(emptyMat - loadedMat == CARGO_COST,
                   "v4.22 M3 cargo death conservation test: losing loaded Lander in E0 deducts exact loadedCargoCost");
        }

        // 13b. A Kind of Home Day 7 F1 deterrence conservation: killing Rocket on F0 beats leaving it alive as F1 bait.
        {
            constexpr int AK_W = 10;
            constexpr int AK_H = 5;
            constexpr int ROW_Y = 2;
            constexpr int SESS_AK = 9434;
            constexpr int ID_RECON = 43401;
            constexpr int ID_CAP = 43402;
            constexpr int ID_ERKT = 43403;
            constexpr int RECON_MOVE = 8;
            constexpr int RKT_MOVE = 5;
            constexpr int RKT_MIN_R = 3;
            constexpr int RKT_MAX_R = 5;
            constexpr int RKT_HP_STEPS = 6;
            constexpr double RKT_REAL_HP = 5.2;
            constexpr int CAP_PTS_HALF = 10;
            constexpr int RAW_TOWN_INC = 1000;
            constexpr int ACTOR_COUNT_TWO = 2;
            constexpr MilliFunds RECON_COST = 4'000'000;
            constexpr MilliFunds RKT_COST = 15'000'000;
            constexpr double RECON_VS_RKT = 65.0;
            constexpr double RKT_VS_INF = 95.0;
            constexpr TilePoint RECON_POS{6, ROW_Y - 1};
            constexpr TilePoint ERKT_POS{6, ROW_Y};
            constexpr TilePoint CAP_POS{3, ROW_Y};

            MobilityCostGrid grid(AK_W, AK_H);
            for (int y = 0; y < AK_H; ++y)
                for (int x = 0; x < AK_W; ++x)
                    grid.setTileCost(x, y, 1);

            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & loc = *locPtr;
            loc.width = AK_W;
            loc.height = AK_H;
            loc.grids.push_back(grid);
            CombatPawn pRecon = makePawn(ID_RECON, RECON_POS, RECON_MOVE, RECON_COST, false);
            CombatPawn pCap = makePawn(ID_CAP, CAP_POS, CAP_MOVE, INF_COST, false);
            pCap.capper = true;
            CombatPawn pRkt = makePawn(ID_ERKT, ERKT_POS, RKT_MOVE, RKT_COST, true, RKT_REAL_HP);
            loc.units = {pRecon, pCap, pRkt};
            loc.weapon = [](int att, int def, int dist) -> double {
                if (att == 0 && def == 2 && dist == 1) return RECON_VS_RKT;
                if (att == 2 && def == 1 && dist >= RKT_MIN_R && dist <= RKT_MAX_R) return RKT_VS_INF;
                return 0.0;
            };
            KnownUnit kRecon = makeKnownUnit(RECON_POS, 0, RECON_MOVE, 1, 1, true, true);
            KnownUnit kCap = makeKnownUnit(CAP_POS, 0, CAP_MOVE, 1, 1, true, true);
            kCap.canCapture = true;
            kCap.capturePoints = CAP_PTS_HALF;
            kCap.captureRate = UNIT_HP_STEPS;
            KnownUnit kRkt = makeKnownUnit(ERKT_POS, 1, RKT_MOVE, RKT_MIN_R, RKT_MAX_R, true, false, RKT_HP_STEPS);
            const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(AK_W, AK_H, {kRecon, kCap, kRkt});
            const std::vector<PropertyFacts> props = {
                PropertyFacts{
                    .buildingIndex = 0, .x = CAP_POS.x, .y = CAP_POS.y,
                    .buildingId = QStringLiteral("TOWN"), .ownerId = NO_OWNER, .visible = true,
                    .baseIncome = RAW_TOWN_INC, .incomePerTurn = RAW_TOWN_INC, .rawIncomePerTurn = RAW_TOWN_INC,
                    .capturable = true, .canProduce = false,
                    .capturerIndex = 1, .capturePoints = CAP_PTS_HALF, .captureRate = UNIT_HP_STEPS,
                    .captureTurnsRemaining = 1,
                },
            };

            CandidateBundle reconWait = makePosBundle(0, RECON_POS, RECON_POS, RECON_COST, FULL_HP);
            CandidateBundle reconKill = makePosBundle(0, RECON_POS, RECON_POS, RECON_COST, FULL_HP);
            {
                FireFacts ff;
                ff.targetUnitId = 2;
                ff.targetReplacementCost = RKT_COST;
                ff.targetHpSteps = RKT_HP_STEPS;
                ff.targetRealHp = RKT_REAL_HP;
                ff.damageSteps = RKT_HP_STEPS;
                ff.counterSteps = 0;
                ff.isolated = OwnFireReport{.damage = RECON_VS_RKT, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                reconKill.bundle.components.push_back(fireComponent(ff));
            }
            CandidateBundle capFinish = makePosBundle(1, CAP_POS, CAP_POS, INF_COST, FULL_HP, -INF_COST / 2, {});
            {
                CaptureFacts cf;
                cf.income = {RAW_TOWN_INC * 1000, 0};
                cf.ownerBefore = OwnerSign::Neutral;
                cf.ownerAfter = OwnerSign::Ours;
                cf.turnsUntilOwned = 0;
                capFinish.bundle.components.push_back(captureComponent(cf));
                auto tf = std::make_shared<ReplyTileFacts>();
                tf->target = CAP_POS;
                ReplyShooterFacts sh;
                sh.slot = 0;
                sh.shooterIndex = 2;
                sh.tile = ERKT_POS;
                sh.dayStartHpSteps = RKT_HP_STEPS;
                sh.distance = RKT_MIN_R;
                sh.live = true;
                sh.direct = false;
                sh.cost = RKT_COST;
                tf->shooters.push_back(sh);
                auto rf = std::make_shared<ReplyFacts>();
                rf->tile = tf;
                rf->actorRealHp = FULL_HP;
                rf->shots.push_back(ReplyShotBase{.rawBase = RKT_VS_INF, .withAmmo = RKT_VS_INF});
                capFinish.replyFacts = rf;
            }
            std::vector<CandidateBundle> reconCands{reconWait, reconKill};
            std::vector<CandidateBundle> capCands{capFinish};
            AssignmentInput in;
            in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            in.unitLinks = {{ID_RECON, RECON_POS}, {ID_CAP, CAP_POS}, {ID_ERKT, ERKT_POS}};
            in.actors = {{0, ID_RECON, reconCands}, {1, ID_CAP, capCands}};
            TurnPlan tp;
            const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_RECON, reconCands[0]));
            tp.claimDestination(a0, RECON_POS);
            const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_CAP, capCands[0]));
            tp.claimDestination(a1, CAP_POS);
            tp.claimCapture(a1, CAP_POS);
            const std::vector<MasterActorSelection> sel{
                {ID_RECON, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {ID_CAP, a1, 0, MasterActorRole::Mutable, 0},
            };
            const auto ord = tp.executionOrder().order;
            const auto built = buildMasterAssignmentProblem(in, {
                .sessionIdentity = SESS_AK, .selections = sel,
                .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
            });
            const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                .width = AK_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                .rowX = CAP_POS.x, .carried = CAP_PTS_HALF, .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                .columns = {{CAP_POS.x, RAW_TOWN_INC * 1000, OwnerSign::Neutral}},
            });
            const ReplyBoard board{.width = AK_W, .height = AK_H, .combat = locPtr};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            loc.workLeft = &work;
            UnifiedTeamEvaluator eval(*built.problem, know, field, props, loc, board, 1, work, dummyHq, dummySlots);
            const UnifiedTeamScore scWait = eval.evaluate(std::array<int, ACTOR_COUNT_TWO>{0, 0});
            const UnifiedTeamScore scKill = eval.evaluate(std::array<int, ACTOR_COUNT_TWO>{1, 0});
            expect(scWait.valid && scKill.valid &&
                       scWait.realizedMaterial <= 0 &&
                       scKill.realizedMaterial > scWait.realizedMaterial &&
                       scKill.strictlyBetterThan(scWait),
                   "v4.22 F1 deterrence conservation test: killing Rocket on F0 beats leaving it alive as F1 bait");
        }

        // 13c. It's War! Day 2 E1 counter-exposure on F1 retaliator: covered Flak is not falsely deterred by Heavy Tank.
        {
            constexpr int IW_W = 14;
            constexpr int IW_H = 5;
            constexpr int ROW_Y = 2;
            constexpr int SESS_IW = 9435;
            constexpr int ID_ARTY = 43501;
            constexpr int ID_HTNK = 43502;
            constexpr int ID_EFLAK = 43503;
            constexpr int ID_ERKT = 43504;
            constexpr int ID_EARTY = 43505;
            constexpr int FLAK_MOVE = 4;
            constexpr int RKT_MOVE = 5;
            constexpr int RKT_MIN_R = 3;
            constexpr int RKT_MAX_R = 5;
            constexpr int ACTOR_COUNT_TWO = 2;
            constexpr MilliFunds FLAK_COST = 8'000'000;
            constexpr MilliFunds RKT_COST = 15'000'000;
            constexpr double FLAK_VS_ARTY = 50.0;
            constexpr double HTNK_VS_FLAK = 105.0;
            constexpr double RKT_VS_HTNK = 55.0;
            constexpr double ARTY_VS_HTNK = 45.0;
            constexpr TilePoint ARTY_EXPOSED{6, ROW_Y};
            constexpr TilePoint ARTY_SAFE{1, ROW_Y};
            constexpr TilePoint HTNK_POS{6, ROW_Y + 1};
            constexpr TilePoint EFLAK_POS{7, ROW_Y};
            constexpr TilePoint ERKT_POS{11, ROW_Y};
            constexpr TilePoint EARTY_POS{9, ROW_Y};

            MobilityCostGrid grid(IW_W, IW_H);
            for (int y = 0; y < IW_H; ++y)
                for (int x = 0; x < IW_W; ++x)
                    grid.setTileCost(x, y, 1);

            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & loc = *locPtr;
            loc.width = IW_W;
            loc.height = IW_H;
            loc.grids.push_back(grid);
            loc.units = {
                makePawn(ID_ARTY, ARTY_EXPOSED, ARTY_MOVE, ARTY_COST, false),
                makePawn(ID_HTNK, HTNK_POS, ARTY_MOVE, MD_COST, false),
                makePawn(ID_EFLAK, EFLAK_POS, FLAK_MOVE, FLAK_COST, true),
                makePawn(ID_ERKT, ERKT_POS, RKT_MOVE, RKT_COST, true),
                makePawn(ID_EARTY, EARTY_POS, ARTY_MOVE, ARTY_COST, true),
            };
            loc.weapon = [](int att, int def, int dist) -> double {
                if (att == 0 && def == 2 && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R) return ARTY_VS_TANK;
                if (att == 2 && def == 0 && dist == 1) return FLAK_VS_ARTY;
                if (att == 1 && def == 2 && dist == 1) return HTNK_VS_FLAK;
                if (att == 3 && def == 1 && dist >= RKT_MIN_R && dist <= RKT_MAX_R) return RKT_VS_HTNK;
                if (att == 4 && def == 1 && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R) return ARTY_VS_HTNK;
                return 0.0;
            };
            loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
            loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };
            const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(IW_W, IW_H, {
                makeKnownUnit(ARTY_EXPOSED, 0, ARTY_MOVE, ARTY_MIN_R, ARTY_MAX_R, true, false),
                makeKnownUnit(HTNK_POS, 0, ARTY_MOVE, 1, 1, true, true),
                makeKnownUnit(EFLAK_POS, 1, FLAK_MOVE, 1, 1, true, true),
                makeKnownUnit(ERKT_POS, 1, RKT_MOVE, RKT_MIN_R, RKT_MAX_R, true, false),
                makeKnownUnit(EARTY_POS, 1, ARTY_MOVE, ARTY_MIN_R, ARTY_MAX_R, true, false),
            });

            CandidateBundle artyStay = makePosBundle(0, ARTY_EXPOSED, ARTY_EXPOSED, ARTY_COST, FULL_HP, -ARTY_COST / 2, {});
            {
                auto tf = std::make_shared<ReplyTileFacts>();
                tf->target = ARTY_EXPOSED;
                ReplyShooterFacts sh;
                sh.slot = 0;
                sh.shooterIndex = 2;
                sh.tile = EFLAK_POS;
                sh.dayStartHpSteps = UNIT_HP_STEPS;
                sh.distance = 1;
                sh.live = true;
                sh.direct = true;
                sh.firingTiles = {EFLAK_POS};
                sh.cost = FLAK_COST;
                tf->shooters.push_back(sh);
                auto rf = std::make_shared<ReplyFacts>();
                rf->tile = tf;
                rf->actorRealHp = FULL_HP;
                rf->shots.push_back(ReplyShotBase{.rawBase = FLAK_VS_ARTY, .withAmmo = FLAK_VS_ARTY});
                artyStay.replyFacts = rf;
            }
            CandidateBundle artyRetreat = makePosBundle(0, ARTY_EXPOSED, ARTY_SAFE, ARTY_COST, FULL_HP);
            CandidateBundle htnkHold = makePosBundle(1, HTNK_POS, HTNK_POS, MD_COST, FULL_HP);
            std::vector<CandidateBundle> artyCands{artyStay, artyRetreat};
            std::vector<CandidateBundle> htnkCands{htnkHold};
            AssignmentInput in;
            in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            in.unitLinks = {{ID_ARTY, ARTY_EXPOSED}, {ID_HTNK, HTNK_POS}, {ID_EFLAK, EFLAK_POS},
                            {ID_ERKT, ERKT_POS}, {ID_EARTY, EARTY_POS}};
            in.actors = {{0, ID_ARTY, artyCands}, {1, ID_HTNK, htnkCands}};
            TurnPlan tp;
            const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_ARTY, artyCands[0]));
            tp.claimDestination(a0, ARTY_EXPOSED);
            const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_HTNK, htnkCands[0]));
            tp.claimDestination(a1, HTNK_POS);
            const std::vector<MasterActorSelection> sel{
                {ID_ARTY, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {ID_HTNK, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
            };
            const auto ord = tp.executionOrder().order;
            const auto built = buildMasterAssignmentProblem(in, {
                .sessionIdentity = SESS_IW, .selections = sel,
                .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
            });
            const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                .width = IW_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
            });
            const ReplyBoard board{.width = IW_W, .height = IW_H, .combat = locPtr};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            loc.workLeft = &work;
            UnifiedTeamEvaluator eval(*built.problem, know, field, {}, loc, board, 1, work, dummyHq, dummySlots);
            const UnifiedTeamScore scStay = eval.evaluate(std::array<int, ACTOR_COUNT_TWO>{0, 0});
            const UnifiedTeamScore scRetreat = eval.evaluate(std::array<int, ACTOR_COUNT_TWO>{1, 0});
            expect(scStay.valid && scRetreat.valid &&
                       scStay.realizedMaterial < 0 &&
                       scRetreat.strictlyBetterThan(scStay),
                   "v4.22 E1 counter-exposure test: Heavy Tank covered by enemy Rocket+Artillery does not deter Flak from hitting Artillery");
        }

        // 12d. Nested transport chain (Infantry inside APC loading into Lander and sailing to an outer island).
        {
            constexpr int NEST_W = 12;
            constexpr int NEST_H = 5;
            constexpr int ROW_Y = 2;
            constexpr int PORT_X = 2;
            constexpr int SEA_MIN_X = 3;
            constexpr int SEA_MAX_X = 6;
            constexpr int SHOAL_X = 7;
            constexpr int SESS_NEST = 9440;
            constexpr int ID_APC = 44001;
            constexpr int ID_INF = 44002;
            constexpr int ID_LANDER = 44003;
            constexpr int APC_MOVE = 6;
            constexpr int LANDER_MOVE = 6;
            constexpr int UNIT_TYPE_INF = 1;
            constexpr int UNIT_TYPE_GROUND = 2;
            constexpr int UNIT_TYPE_NAVAL = 16;
            constexpr MilliFunds APC_COST = 5'000'000;
            constexpr MilliFunds LANDER_COST = 12'000'000;
            constexpr int RAW_TOWN_INC = 1000;
            constexpr int ACTOR_COUNT_TWO = 2;
            constexpr TilePoint APC_ORIG{1, ROW_Y};
            constexpr TilePoint LANDER_ORIG{PORT_X, ROW_Y};
            constexpr TilePoint LANDER_SAIL{SHOAL_X, ROW_Y};
            constexpr TilePoint OUTER_TOWN_A{SHOAL_X + 2, ROW_Y};
            constexpr TilePoint OUTER_TOWN_B{SHOAL_X + 3, ROW_Y};

            MobilityCostGrid landGrid(NEST_W, NEST_H);
            MobilityCostGrid seaGrid(NEST_W, NEST_H);
            for (int y = 0; y < NEST_H; ++y)
            {
                for (int x = 0; x < NEST_W; ++x)
                {
                    const bool isSea = x >= SEA_MIN_X && x <= SEA_MAX_X;
                    const bool isPortOrShoal = x == PORT_X || x == SHOAL_X;
                    landGrid.setTileCost(x, y, isSea ? IMPASSABLE_COST : 1);
                    seaGrid.setTileCost(x, y, (isSea || isPortOrShoal) ? 1 : IMPASSABLE_COST);
                }
            }

            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & loc = *locPtr;
            loc.width = NEST_W;
            loc.height = NEST_H;
            loc.grids = {landGrid, seaGrid};

            CombatPawn pApc = makePawn(ID_APC, APC_ORIG, APC_MOVE, APC_COST, false);
            pApc.unitType = UNIT_TYPE_GROUND;
            pApc.grid = 0;
            pApc.travelGrid = 0;
            pApc.loadingPlace = 1;
            pApc.loadedUnitCount = 1;
            pApc.transportCapacity = true;
            pApc.loadedCargoKis = {1};
            pApc.loadedCargoCost = INF_COST;

            CombatPawn pInf = makePawn(ID_INF, APC_ORIG, CAP_MOVE, INF_COST, false);
            pInf.present = false;
            pInf.capper = true;
            pInf.unitType = UNIT_TYPE_INF;
            pInf.grid = 0;
            pInf.travelGrid = 0;
            pInf.carrierKnowledgeIndex = 0;
            pInf.cargoSlotIndex = 0;

            CombatPawn pLander = makePawn(ID_LANDER, LANDER_ORIG, LANDER_MOVE, LANDER_COST, false);
            pLander.unitType = UNIT_TYPE_NAVAL;
            pLander.grid = 1;
            pLander.travelGrid = 1;
            pLander.loadingPlace = 2;
            pLander.transportCapacity = true;
            pLander.compatiblePassengerKis = {0};

            loc.units = {pApc, pInf, pLander};
            loc.weapon = [](int, int, int) -> double { return 0.0; };

            KnownUnit kApc = makeKnownUnit(APC_ORIG, 0, APC_MOVE, 0, 0, false, false);
            KnownUnit kInf = makeKnownUnit(APC_ORIG, 0, CAP_MOVE, 1, 1, true, true);
            kInf.carrier = 0;
            kInf.canCapture = true;
            kInf.captureRate = UNIT_HP_STEPS;
            KnownUnit kLander = makeKnownUnit(LANDER_ORIG, 0, LANDER_MOVE, 0, 0, false, false);
            const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(NEST_W, NEST_H, {kApc, kInf, kLander});
            const std::vector<PropertyFacts> props = {
                PropertyFacts{
                    .buildingIndex = 0, .x = OUTER_TOWN_A.x, .y = OUTER_TOWN_A.y,
                    .buildingId = QStringLiteral("TOWN"), .ownerId = NO_OWNER, .visible = true,
                    .baseIncome = RAW_TOWN_INC, .incomePerTurn = RAW_TOWN_INC, .rawIncomePerTurn = RAW_TOWN_INC,
                    .capturable = true, .canProduce = false,
                },
                PropertyFacts{
                    .buildingIndex = 1, .x = OUTER_TOWN_B.x, .y = OUTER_TOWN_B.y,
                    .buildingId = QStringLiteral("TOWN"), .ownerId = NO_OWNER, .visible = true,
                    .baseIncome = RAW_TOWN_INC, .incomePerTurn = RAW_TOWN_INC, .rawIncomePerTurn = RAW_TOWN_INC,
                    .capturable = true, .canProduce = false,
                },
            };

            CandidateBundle apcWait = makePosBundle(0, APC_ORIG, APC_ORIG, APC_COST, FULL_HP);
            CandidateBundle apcLoad = makePosBundle(0, APC_ORIG, LANDER_ORIG, APC_COST, FULL_HP);
            {
                ServiceFacts sf;
                sf.partnerUnitId = 2;
                sf.serviceKind = ServiceActionKind::Load;
                sf.transportSlotsAvailable = 2;
                apcLoad.bundle.components.push_back(serviceComponent(sf));
            }
            CandidateBundle landerWait = makePosBundle(2, LANDER_ORIG, LANDER_ORIG, LANDER_COST, FULL_HP);
            CandidateBundle landerSail = makePosBundle(2, LANDER_ORIG, LANDER_SAIL, LANDER_COST, FULL_HP);

            std::vector<CandidateBundle> apcCands{apcWait, apcLoad};
            std::vector<CandidateBundle> landerCands{landerWait, landerSail};
            AssignmentInput in;
            in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            in.unitLinks = {{ID_APC, APC_ORIG}, {NO_UNIT, INVALID_TILE}, {ID_LANDER, LANDER_ORIG}};
            in.actors = {{0, ID_APC, apcCands}, {2, ID_LANDER, landerCands}};
            TurnPlan tp;
            const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_APC, apcCands[0]));
            tp.claimDestination(a0, APC_ORIG);
            const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_LANDER, landerCands[0]));
            tp.claimDestination(a1, LANDER_ORIG);
            const std::vector<MasterActorSelection> sel{
                {ID_APC, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {ID_LANDER, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
            };
            const auto ord = tp.executionOrder().order;
            const auto built = buildMasterAssignmentProblem(in, {
                .sessionIdentity = SESS_NEST, .selections = sel,
                .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
            });
            const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                .width = NEST_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
            });
            const ReplyBoard board{.width = NEST_W, .height = NEST_H, .combat = locPtr};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            loc.workLeft = &work;
            UnifiedTeamEvaluator eval(*built.problem, know, field, props, loc, board, 1, work, dummyHq, dummySlots);
            const UnifiedTeamScore scWait = eval.evaluate(std::array<int, ACTOR_COUNT_TWO>{0, 0});
            const UnifiedTeamScore scNestedLoadSail = eval.evaluate(std::array<int, ACTOR_COUNT_TWO>{1, 1});
            expect(scWait.valid && scNestedLoadSail.valid &&
                       scNestedLoadSail.strictlyBetterThan(scWait),
                   "v4.22 M3 nested transport test: loaded APC (carrying Infantry) boarding Lander and sailing to outer island strictly beats waiting");
        }

        // 12e. Combat transport speedup (B-Copter into Cruiser) & transporterRefresh compatibility.
        {
            constexpr int SPD_W = 16;
            constexpr int SPD_H = 5;
            constexpr int ROW_Y = 2;
            constexpr int SESS_SPD = 9441;
            constexpr int ID_BCOPT = 44101;
            constexpr int ID_CRUISER = 44102;
            constexpr int ID_ETANK = 44103;
            constexpr int BCOPT_MOVE = 6;
            constexpr int CRUISER_MOVE = 6;
            constexpr int TANK_MOVE = 6;
            constexpr int UNIT_TYPE_AIR = 4;
            constexpr int UNIT_TYPE_NAVAL = 16;
            constexpr MilliFunds BCOPT_COST = 9'000'000;
            constexpr MilliFunds CRUISER_COST = 18'000'000;
            constexpr MilliFunds TANK_COST = 7'000'000;
            constexpr double BCOPT_VS_TANK = 55.0;
            constexpr int ACTOR_COUNT_TWO = 2;
            constexpr TilePoint BCOPT_ORIG{1, ROW_Y};
            constexpr TilePoint CRUISER_ORIG{6, ROW_Y};
            constexpr TilePoint CRUISER_SAIL{12, ROW_Y};
            constexpr TilePoint ENEMY_POS{14, ROW_Y};

            MobilityCostGrid openGrid(SPD_W, SPD_H);
            for (int y = 0; y < SPD_H; ++y)
                for (int x = 0; x < SPD_W; ++x)
                    openGrid.setTileCost(x, y, 1);

            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & loc = *locPtr;
            loc.width = SPD_W;
            loc.height = SPD_H;
            loc.grids = {openGrid};
            loc.transporterRefresh = true;

            CombatPawn pCopt = makePawn(ID_BCOPT, BCOPT_ORIG, BCOPT_MOVE, BCOPT_COST, false);
            pCopt.unitType = UNIT_TYPE_AIR;
            pCopt.hasNativeWeapon = true;
            CombatPawn pCruiser = makePawn(ID_CRUISER, CRUISER_ORIG, CRUISER_MOVE, CRUISER_COST, false);
            pCruiser.unitType = UNIT_TYPE_NAVAL;
            pCruiser.loadingPlace = 2;
            pCruiser.transportCapacity = true;
            pCruiser.compatiblePassengerKis = {0};
            CombatPawn pEnemy = makePawn(ID_ETANK, ENEMY_POS, TANK_MOVE, TANK_COST, true);
            pEnemy.hasNativeWeapon = true;
            loc.units = {pCopt, pCruiser, pEnemy};
            loc.weapon = [&](int a, int b, int) -> double {
                return (a == 0 && b == 2) ? BCOPT_VS_TANK : 0.0;
            };

            const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(SPD_W, SPD_H, {
                makeKnownUnit(BCOPT_ORIG, 0, BCOPT_MOVE, 1, 1, true, true),
                makeKnownUnit(CRUISER_ORIG, 0, CRUISER_MOVE, 1, 1, true, true),
                makeKnownUnit(ENEMY_POS, 1, TANK_MOVE, 1, 1, true, true),
            });

            CandidateBundle coptFly = makePosBundle(0, BCOPT_ORIG, TilePoint{7, ROW_Y}, BCOPT_COST, FULL_HP);
            CandidateBundle coptLoad = makePosBundle(0, BCOPT_ORIG, CRUISER_ORIG, BCOPT_COST, FULL_HP);
            {
                ServiceFacts sf;
                sf.partnerUnitId = 1;
                sf.serviceKind = ServiceActionKind::Load;
                sf.transportSlotsAvailable = 2;
                coptLoad.bundle.components.push_back(serviceComponent(sf));
            }
            CandidateBundle cruiserWait = makePosBundle(1, CRUISER_ORIG, CRUISER_ORIG, CRUISER_COST, FULL_HP);
            CandidateBundle cruiserSailUnload = makePosBundle(1, CRUISER_ORIG, CRUISER_SAIL, CRUISER_COST, FULL_HP);
            {
                ServiceFacts sf;
                sf.partnerUnitId = 0;
                sf.partnerReplacementCost = BCOPT_COST;
                sf.partnerHpStepsBefore = UNIT_HP_STEPS;
                sf.partnerHpStepsAfter = UNIT_HP_STEPS;
                sf.serviceKind = ServiceActionKind::Unload;
                sf.unloadTile = TilePoint{CRUISER_SAIL.x + 1, ROW_Y};
                sf.cargoSlot = 0;
                sf.cargoKnowledgeIndex = 0;
                cruiserSailUnload.bundle.components.push_back(serviceComponent(sf));
            }

            std::vector<CandidateBundle> coptCands{coptFly, coptLoad};
            std::vector<CandidateBundle> cruiserCands{cruiserWait, cruiserSailUnload};
            AssignmentInput in;
            in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            in.unitLinks = {{ID_BCOPT, BCOPT_ORIG}, {ID_CRUISER, CRUISER_ORIG}, {ID_ETANK, ENEMY_POS}};
            in.actors = {{0, ID_BCOPT, coptCands}, {1, ID_CRUISER, cruiserCands}};
            TurnPlan tp;
            const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_BCOPT, coptCands[0]));
            tp.claimDestination(a0, TilePoint{7, ROW_Y});
            const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_CRUISER, cruiserCands[0]));
            tp.claimDestination(a1, CRUISER_ORIG);
            const std::vector<MasterActorSelection> sel{
                {ID_BCOPT, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {ID_CRUISER, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
            };
            const auto ord = tp.executionOrder().order;
            const auto built = buildMasterAssignmentProblem(in, {
                .sessionIdentity = SESS_SPD, .selections = sel,
                .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
            });
            // Conditional Unload without passenger Load must be rejected; paired Load+Sail+Unload must order Load before Unload.
            const auto orphanUnload = replayMasterAssignment(
                *built.problem, std::array<int, ACTOR_COUNT_TWO>{0, 1}, in.replyPrediction, false);
            const auto pairedLoadUnload = replayMasterAssignment(
                *built.problem, std::array<int, ACTOR_COUNT_TWO>{1, 1}, in.replyPrediction, false);
            const auto pairedOrd = pairedLoadUnload.plan.executionOrder();
            int loadIdx = -1;
            int unloadIdx = -1;
            for (int i = 0; i < static_cast<int>(pairedOrd.order.size()); ++i)
            {
                const auto & act = pairedLoadUnload.plan.action(pairedOrd.order[static_cast<std::size_t>(i)]);
                if (act.unitId == ID_BCOPT) loadIdx = i;
                if (act.unitId == ID_CRUISER) unloadIdx = i;
            }
            expect(orphanUnload.error == MasterAssignmentReplayError::DependencyRejected &&
                       pairedLoadUnload.error == MasterAssignmentReplayError::None &&
                       pairedOrd.cycleMembers.empty() && loadIdx >= 0 && unloadIdx >= 0 && loadIdx < unloadIdx,
                   "v4.22 M3 zero-replan conditional Unload test: orphan conditional Unload rejected, paired Load+Sail+Unload ordered cleanly");

            const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                .width = SPD_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
            });
            const ReplyBoard board{.width = SPD_W, .height = SPD_H, .combat = locPtr};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            loc.workLeft = &work;
            UnifiedTeamEvaluator eval(*built.problem, know, field, {}, loc, board, 1, work, dummyHq, dummySlots);
            const UnifiedTeamScore scSoloFly = eval.evaluate(std::array<int, ACTOR_COUNT_TWO>{0, 0});
            const UnifiedTeamScore scCruiserBoost = eval.evaluate(std::array<int, ACTOR_COUNT_TWO>{1, 1});
            expect(scSoloFly.valid && scCruiserBoost.valid &&
                       scCruiserBoost.strictlyBetterThan(scSoloFly),
                   "v4.22 M3 combat transport speedup test: zero-replan B-Copter Load + Cruiser Sail+Unload strictly beats flying solo");
        }

        // 12f. Symmetric enemy transport continuation mirror (-D_enemy): killing or blocking an enemy transport cancels its threat.
        {
            constexpr int ET_W = 10;
            constexpr int ET_H = 5;
            constexpr int ROW_Y = 2;
            constexpr int SESS_ET = 9442;
            constexpr int ID_AA = 44201;
            constexpr int ID_ETHELI = 44202;
            constexpr int ID_EINF = 44203;
            constexpr int ID_EFILL = 44204;
            constexpr int AA_MOVE = 6;
            constexpr int THELI_MOVE = 6;
            constexpr int UNIT_TYPE_INF = 1;
            constexpr int UNIT_TYPE_GROUND = 2;
            constexpr int UNIT_TYPE_AIR = 4;
            constexpr MilliFunds AA_COST = 8'000'000;
            constexpr MilliFunds THELI_COST = 5'000'000;
            constexpr MilliFunds FILL_COST = 6'000'000;
            constexpr int RAW_TOWN_INC = 1000;
            constexpr double AA_LETHAL_DMG = 120.0;
            constexpr TilePoint AA_POS{4, ROW_Y};
            constexpr TilePoint ETHELI_POS{5, ROW_Y};
            constexpr TilePoint EFILL_POS{3, ROW_Y};
            constexpr TilePoint OWN_HQ_POS{8, ROW_Y};

            MobilityCostGrid openGrid(ET_W, ET_H);
            for (int y = 0; y < ET_H; ++y)
                for (int x = 0; x < ET_W; ++x)
                    openGrid.setTileCost(x, y, 1);

            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & loc = *locPtr;
            loc.width = ET_W;
            loc.height = ET_H;
            loc.grids = {openGrid};

            CombatPawn pAa = makePawn(ID_AA, AA_POS, AA_MOVE, AA_COST, false);
            pAa.unitType = UNIT_TYPE_GROUND;
            pAa.hasNativeWeapon = true;

            CombatPawn pEHeli = makePawn(ID_ETHELI, ETHELI_POS, THELI_MOVE, THELI_COST, true);
            pEHeli.unitType = UNIT_TYPE_AIR;
            pEHeli.loadingPlace = 1;
            pEHeli.loadedUnitCount = 1;
            pEHeli.transportCapacity = true;
            pEHeli.loadedCargoKis = {2};
            pEHeli.loadedCargoCost = INF_COST;

            CombatPawn pEInf = makePawn(ID_EINF, ETHELI_POS, CAP_MOVE, INF_COST, true);
            pEInf.present = false;
            pEInf.capper = true;
            pEInf.unitType = UNIT_TYPE_INF;
            pEInf.carrierKnowledgeIndex = 1;
            pEInf.cargoSlotIndex = 0;

            // Identical total chassis+cargo cost ($6,000) non-transport enemy target to isolate -D_enemy threat denial.
            CombatPawn pEFill = makePawn(ID_EFILL, EFILL_POS, AA_MOVE, FILL_COST, true);
            pEFill.unitType = UNIT_TYPE_GROUND;

            loc.units = {pAa, pEHeli, pEInf, pEFill};
            loc.weapon = [&](int a, int b, int) -> double {
                return (a == 0 && (b == 1 || b == 3)) ? AA_LETHAL_DMG : 0.0;
            };
            loc.ownFire = [&](int a, TilePoint, int b, double, double, std::array<int, 2>) -> OwnFireReport {
                if (a != 0 || (b != 1 && b != 3))
                    return OwnFireReport{};
                return OwnFireReport{.damage = AA_LETHAL_DMG, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
            };

            KnownUnit kAa = makeKnownUnit(AA_POS, 0, AA_MOVE, 1, 1, true, true);
            KnownUnit kEHeli = makeKnownUnit(ETHELI_POS, 1, THELI_MOVE, 0, 0, false, false);
            KnownUnit kEInf = makeKnownUnit(ETHELI_POS, 1, CAP_MOVE, 1, 1, true, true);
            kEInf.carrier = 1;
            kEInf.canCapture = true;
            kEInf.captureRate = UNIT_HP_STEPS;
            KnownUnit kEFill = makeKnownUnit(EFILL_POS, 1, AA_MOVE, 0, 0, false, false);
            const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(ET_W, ET_H, {kAa, kEHeli, kEInf, kEFill});
            PropertyFacts hqProp;
            hqProp.buildingIndex = 0;
            hqProp.x = OWN_HQ_POS.x;
            hqProp.y = OWN_HQ_POS.y;
            hqProp.buildingId = QStringLiteral("HQ");
            hqProp.ownerId = 0;
            hqProp.visible = true;
            hqProp.baseIncome = RAW_TOWN_INC;
            hqProp.incomePerTurn = RAW_TOWN_INC;
            hqProp.rawIncomePerTurn = RAW_TOWN_INC;
            hqProp.capturable = true;
            hqProp.canProduce = false;
            hqProp.objective = ObjectiveKind::Headquarters;
            const std::vector<PropertyFacts> props = {hqProp};

            CandidateBundle aaWait = makePosBundle(0, AA_POS, AA_POS, AA_COST, FULL_HP);
            CandidateBundle aaKillHeli = makePosBundle(0, AA_POS, AA_POS, AA_COST, FULL_HP);
            {
                FireFacts ff;
                ff.targetUnitId = 1;
                ff.targetTile = ETHELI_POS;
                ff.targetReplacementCost = THELI_COST;
                ff.targetHpSteps = UNIT_HP_STEPS;
                ff.targetRealHp = FULL_HP;
                ff.damageSteps = UNIT_HP_STEPS;
                ff.counterSteps = 0;
                ff.isolated = OwnFireReport{.damage = AA_LETHAL_DMG, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                aaKillHeli.bundle.components.push_back(fireComponent(ff));
            }
            CandidateBundle aaKillFill = makePosBundle(0, AA_POS, AA_POS, AA_COST, FULL_HP);
            {
                FireFacts ff;
                ff.targetUnitId = 3;
                ff.targetTile = EFILL_POS;
                ff.targetReplacementCost = FILL_COST;
                ff.targetHpSteps = UNIT_HP_STEPS;
                ff.targetRealHp = FULL_HP;
                ff.damageSteps = UNIT_HP_STEPS;
                ff.counterSteps = 0;
                ff.isolated = OwnFireReport{.damage = AA_LETHAL_DMG, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                aaKillFill.bundle.components.push_back(fireComponent(ff));
            }
            std::vector<CandidateBundle> aaCands{aaWait, aaKillHeli, aaKillFill};
            AssignmentInput in;
            in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            in.unitLinks = {{ID_AA, AA_POS}, {ID_ETHELI, ETHELI_POS}, {NO_UNIT, INVALID_TILE}, {ID_EFILL, EFILL_POS}};
            in.actors = {{0, ID_AA, aaCands}};
            TurnPlan tp;
            const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_AA, aaCands[0]));
            tp.claimDestination(a0, AA_POS);
            const std::vector<MasterActorSelection> sel{{ID_AA, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
            const auto ord = tp.executionOrder().order;
            const auto built = buildMasterAssignmentProblem(in, {
                .sessionIdentity = SESS_ET, .selections = sel,
                .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
            });
            const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                .width = ET_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
            });
            const ReplyBoard board{.width = ET_W, .height = ET_H, .combat = locPtr};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            loc.workLeft = &work;
            UnifiedTeamEvaluator eval(*built.problem, know, field, props, loc, board, 1, work, dummyHq, dummySlots);
            const UnifiedTeamScore scKillHeli = eval.evaluate(std::array<int, 1>{1});
            const UnifiedTeamScore scKillFill = eval.evaluate(std::array<int, 1>{2});
            expect(scKillHeli.valid && scKillFill.valid &&
                       scKillHeli.strictlyBetterThan(scKillFill),
                   "v4.22 M3 enemy transport mirror test: shooting down loaded enemy T-Copter heading for HQ strictly beats equal-cost non-transport target");
        }

        // 12g. Guarded Enemy HQ masking & unguarded middle-island priority (Star Islands Day 11 hovering regression).
        {
            constexpr int HQM_W = 14;
            constexpr int HQM_H = 5;
            constexpr int ROW_Y = 2;
            constexpr int SESS_HQM = 9443;
            constexpr int ID_HELI = 44301;
            constexpr int ID_INF = 44302;
            constexpr int ID_EAA = 44303;
            constexpr int THELI_MOVE = 6;
            constexpr int AA_MOVE = 6;
            constexpr int UNIT_TYPE_INF = 1;
            constexpr int UNIT_TYPE_GROUND = 2;
            constexpr int UNIT_TYPE_AIR = 4;
            constexpr MilliFunds THELI_COST = 5'000'000;
            constexpr MilliFunds AA_COST = 8'000'000;
            constexpr int RAW_TOWN_INC = 1000;
            constexpr double AA_VS_INF = 105.0;
            constexpr TilePoint HELI_START{6, ROW_Y};
            constexpr TilePoint TOWARD_MID{3, ROW_Y};
            constexpr TilePoint TOWARD_HQ{9, ROW_Y};
            constexpr TilePoint MID_TOWN{2, ROW_Y};
            constexpr TilePoint ENEMY_HQ{12, ROW_Y};
            constexpr TilePoint EAA_POS{11, ROW_Y};

            MobilityCostGrid airGrid(HQM_W, HQM_H);
            MobilityCostGrid footGrid(HQM_W, HQM_H);
            for (int y = 0; y < HQM_H; ++y)
            {
                for (int x = 0; x < HQM_W; ++x)
                {
                    airGrid.setTileCost(x, y, 1);
                    const bool isIsland = (x >= 1 && x <= 3) || (x >= 10 && x <= 12);
                    footGrid.setTileCost(x, y, isIsland ? 1 : IMPASSABLE_COST);
                }
            }

            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & loc = *locPtr;
            loc.width = HQM_W;
            loc.height = HQM_H;
            loc.grids = {footGrid, airGrid};

            CombatPawn pHeli = makePawn(ID_HELI, HELI_START, THELI_MOVE, THELI_COST, false);
            pHeli.unitType = UNIT_TYPE_AIR;
            pHeli.grid = 1;
            pHeli.travelGrid = 1;
            pHeli.hasNativeWeapon = false;
            pHeli.loadingPlace = 1;
            pHeli.loadedUnitCount = 1;
            pHeli.transportCapacity = true;
            pHeli.loadedCargoKis = {1};
            pHeli.loadedCargoCost = INF_COST;

            CombatPawn pInf = makePawn(ID_INF, HELI_START, CAP_MOVE, INF_COST, false);
            pInf.present = false;
            pInf.capper = true;
            pInf.unitType = UNIT_TYPE_INF;
            pInf.grid = 0;
            pInf.carrierKnowledgeIndex = 0;
            pInf.cargoSlotIndex = 0;

            CombatPawn pEaa = makePawn(ID_EAA, EAA_POS, AA_MOVE, AA_COST, true);
            pEaa.unitType = UNIT_TYPE_GROUND;
            pEaa.grid = 0;
            pEaa.hasNativeWeapon = true;

            loc.units = {pHeli, pInf, pEaa};
            loc.weapon = [&](int a, int b, int) -> double {
                return (a == 2 && b == 1) ? AA_VS_INF : 0.0;
            };
            loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
            loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };

            KnownUnit kHeli = makeKnownUnit(HELI_START, 0, THELI_MOVE, 0, 0, false, false);
            KnownUnit kInf = makeKnownUnit(HELI_START, 0, CAP_MOVE, 1, 1, true, true);
            kInf.carrier = 0;
            kInf.canCapture = true;
            kInf.captureRate = UNIT_HP_STEPS;
            KnownUnit kEaa = makeKnownUnit(EAA_POS, 1, AA_MOVE, 1, 1, true, true);
            const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(HQM_W, HQM_H, {kHeli, kInf, kEaa});

            PropertyFacts midProp;
            midProp.buildingIndex = 0;
            midProp.x = MID_TOWN.x;
            midProp.y = MID_TOWN.y;
            midProp.buildingId = QStringLiteral("TOWN");
            midProp.ownerId = NO_OWNER;
            midProp.visible = true;
            midProp.baseIncome = RAW_TOWN_INC;
            midProp.incomePerTurn = RAW_TOWN_INC;
            midProp.rawIncomePerTurn = RAW_TOWN_INC;
            midProp.capturable = true;

            PropertyFacts hqProp;
            hqProp.buildingIndex = 1;
            hqProp.x = ENEMY_HQ.x;
            hqProp.y = ENEMY_HQ.y;
            hqProp.buildingId = QStringLiteral("HQ");
            hqProp.ownerId = 1;
            hqProp.visible = true;
            hqProp.baseIncome = RAW_TOWN_INC;
            hqProp.incomePerTurn = RAW_TOWN_INC;
            hqProp.rawIncomePerTurn = RAW_TOWN_INC;
            hqProp.capturable = true;
            hqProp.objective = ObjectiveKind::Headquarters;
            const std::vector<PropertyFacts> props = {midProp, hqProp};

            CandidateBundle heliToMid = makePosBundle(0, HELI_START, TOWARD_MID, THELI_COST, FULL_HP);
            CandidateBundle heliToHq = makePosBundle(0, HELI_START, TOWARD_HQ, THELI_COST, FULL_HP);
            std::vector<CandidateBundle> heliCands{heliToMid, heliToHq};
            AssignmentInput in;
            in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            in.unitLinks = {{ID_HELI, HELI_START}, {NO_UNIT, INVALID_TILE}, {ID_EAA, EAA_POS}};
            in.actors = {{0, ID_HELI, heliCands}};
            TurnPlan tp;
            const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_HELI, heliCands[0]));
            tp.claimDestination(a0, TOWARD_MID);
            const std::vector<MasterActorSelection> sel{{ID_HELI, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
            const auto ord = tp.executionOrder().order;
            const auto built = buildMasterAssignmentProblem(in, {
                .sessionIdentity = SESS_HQM, .selections = sel,
                .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
            });
            const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                .width = HQM_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
            });
            const ReplyBoard board{.width = HQM_W, .height = HQM_H, .combat = locPtr};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            loc.workLeft = &work;
            UnifiedTeamEvaluator eval(*built.problem, know, field, props, loc, board, 1, work, dummyHq, dummySlots);
            const UnifiedTeamScore scMid = eval.evaluate(std::array<int, 1>{0});
            const UnifiedTeamScore scHq = eval.evaluate(std::array<int, 1>{1});
            expect(scMid.valid && scHq.valid && scMid.transportValue > 0 &&
                       scMid.strictlyBetterThan(scHq),
                   "v4.22 M3 guarded Enemy HQ masking: loaded T-Copter targets unguarded middle island instead of hovering over AA-guarded Enemy HQ");
        }
    }
}
