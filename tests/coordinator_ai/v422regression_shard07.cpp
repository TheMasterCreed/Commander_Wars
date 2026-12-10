#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O0,no-var-tracking,no-var-tracking-assignments")
#endif
#include "tests/coordinator_ai/v422regression_common.h"

namespace V422RegressionTests
{
    void runShard07(ExpectFn expect)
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

        // 14d-3 (#282 + #283): Multi-Lander convoy pooling (S_convoy telescoping) + indirect screen parity across Sections 1-3.
        {
            constexpr int CV_W = 12;
            constexpr int CV_H = 3;
            constexpr int SESS_CV = 9452;
            constexpr int TR_MOVE = 6;
            constexpr int ARTY_MOVE = 5;
            constexpr MilliFunds LANDER_COST = 12'000'000;
            constexpr int RAW_TOWN_INC = 1000;
            constexpr int SEA_MAX_X = 7;
            constexpr TilePoint TR1_POS{0, 1};
            constexpr TilePoint TR2_POS{0, 2};
            constexpr TilePoint TR3_POS{0, 0};
            constexpr TilePoint ISLAND_TOWN{9, 1};
            constexpr TilePoint GUARD1_POS{10, 1};
            constexpr TilePoint GUARD2_POS{10, 2};
            constexpr int ID_TR1 = 45201;
            constexpr int ID_TR2 = 45202;
            constexpr int ID_TR3 = 45203;
            constexpr int ID_C1 = 45204;
            constexpr int ID_C2 = 45205;
            constexpr int ID_CAP = 45206;
            constexpr int ID_G1 = 45207;
            constexpr int ID_G2 = 45208;
            constexpr int KI_C1 = 3;
            constexpr int KI_C2 = 4;
            constexpr int KI_CAP = 5;
            constexpr int KI_G1 = 6;
            constexpr int KI_G2 = 7;

            MobilityCostGrid landGrid(CV_W, CV_H);
            MobilityCostGrid seaGrid(CV_W, CV_H);
            for (int y = 0; y < CV_H; ++y)
            {
                for (int x = 0; x < CV_W; ++x)
                {
                    landGrid.setTileCost(x, y, x >= SEA_MAX_X ? 1 : IMPASSABLE_COST);
                    seaGrid.setTileCost(x, y, x <= SEA_MAX_X ? 1 : IMPASSABLE_COST);
                }
            }
            PropertyFacts townProp;
            townProp.buildingIndex = 0;
            townProp.x = ISLAND_TOWN.x;
            townProp.y = ISLAND_TOWN.y;
            townProp.buildingId = QStringLiteral("TOWN");
            townProp.ownerId = -1;
            townProp.visible = true;
            townProp.baseIncome = RAW_TOWN_INC;
            townProp.incomePerTurn = RAW_TOWN_INC;
            townProp.rawIncomePerTurn = RAW_TOWN_INC;
            townProp.capturable = true;
            const std::vector<PropertyFacts> props = {townProp};

            const auto evalConvoyTransport = [&](bool includeSecondTank, bool secondCargoIsArty, int sessOff) -> MilliFunds {
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = CV_W;
                loc.height = CV_H;
                loc.grids = {landGrid, seaGrid};

                CombatPawn pTr1 = makePawn(ID_TR1, TR1_POS, TR_MOVE, LANDER_COST, false);
                pTr1.grid = 1;
                pTr1.travelGrid = 1;
                pTr1.hasNativeWeapon = false;
                pTr1.loadingPlace = 2;
                pTr1.transportCapacity = true;
                pTr1.loadedUnitCount = 1;
                pTr1.loadedCargoKis = {KI_C1};
                pTr1.loadedCargoCost = secondCargoIsArty ? ARTY_COST : TANK_COST;

                CombatPawn pTr2 = makePawn(ID_TR2, TR2_POS, TR_MOVE, LANDER_COST, false);
                pTr2.grid = 1;
                pTr2.travelGrid = 1;
                pTr2.hasNativeWeapon = false;
                pTr2.loadingPlace = 2;
                pTr2.transportCapacity = true;
                if (includeSecondTank)
                {
                    pTr2.loadedUnitCount = 1;
                    pTr2.loadedCargoKis = {KI_C2};
                    pTr2.loadedCargoCost = TANK_COST;
                }

                CombatPawn pTr3 = makePawn(ID_TR3, TR3_POS, TR_MOVE, LANDER_COST, false);
                pTr3.grid = 1;
                pTr3.travelGrid = 1;
                pTr3.hasNativeWeapon = false;
                pTr3.loadingPlace = 2;
                pTr3.transportCapacity = true;
                pTr3.loadedUnitCount = 1;
                pTr3.loadedCargoKis = {KI_CAP};
                pTr3.loadedCargoCost = INF_COST;

                CombatPawn pC1 = makePawn(ID_C1, TR1_POS, secondCargoIsArty ? ARTY_MOVE : TANK_MOVE,
                                          secondCargoIsArty ? ARTY_COST : TANK_COST, false);
                pC1.present = false;
                pC1.grid = 0;
                pC1.travelGrid = 0;
                pC1.hasNativeWeapon = true;
                pC1.carrierKnowledgeIndex = 0;

                CombatPawn pC2 = makePawn(ID_C2, TR2_POS, TANK_MOVE, TANK_COST, false);
                pC2.present = false;
                pC2.grid = 0;
                pC2.travelGrid = 0;
                pC2.hasNativeWeapon = true;
                pC2.carrierKnowledgeIndex = includeSecondTank ? 1 : NO_UNIT;

                CombatPawn pCap = makePawn(ID_CAP, TR3_POS, CAP_MOVE, INF_COST, false);
                pCap.present = false;
                pCap.capper = true;
                pCap.grid = 0;
                pCap.travelGrid = 0;
                pCap.hasNativeWeapon = true;
                pCap.carrierKnowledgeIndex = 2;

                CombatPawn pG1 = makePawn(ID_G1, GUARD1_POS, TANK_MOVE, TANK_COST, true);
                pG1.grid = 0;
                pG1.travelGrid = 0;
                pG1.hasNativeWeapon = true;
                CombatPawn pG2 = makePawn(ID_G2, GUARD2_POS, TANK_MOVE, TANK_COST, true);
                pG2.grid = 0;
                pG2.travelGrid = 0;
                pG2.hasNativeWeapon = true;
                loc.units = {pTr1, pTr2, pTr3, pC1, pC2, pCap, pG1, pG2};
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [&](int atk, int def, int dist) -> double {
                    const bool atkGuard = (atk == KI_G1 || atk == KI_G2);
                    const bool defGuard = (def == KI_G1 || def == KI_G2);
                    if (atkGuard == defGuard)
                        return 0.0;
                    if (atk == KI_C1 && secondCargoIsArty)
                        return (dist >= ARTY_MIN_R && dist <= ARTY_MAX_R) ? ARTY_VS_TANK : 0.0;
                    if (dist != 1)
                        return 0.0;
                    if (atk == KI_C1 || atk == KI_C2)
                        return TANK_VS_TANK;
                    if (atkGuard && def == KI_C1 && secondCargoIsArty)
                        return TANK_VS_ARTY;
                    if (atkGuard && (def == KI_C1 || def == KI_C2))
                        return TANK_VS_TANK;
                    if (atkGuard && def == KI_CAP)
                        return TANK_VS_INF;
                    return 0.0;
                };
                loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };

                KnownUnit kTr1 = makeKnownUnit(TR1_POS, 0, TR_MOVE, 0, 0, false, false);
                KnownUnit kTr2 = makeKnownUnit(TR2_POS, 0, TR_MOVE, 0, 0, false, false);
                KnownUnit kTr3 = makeKnownUnit(TR3_POS, 0, TR_MOVE, 0, 0, false, false);
                KnownUnit kC1 = makeKnownUnit(TR1_POS, 0, secondCargoIsArty ? ARTY_MOVE : TANK_MOVE,
                                              secondCargoIsArty ? ARTY_MIN_R : 1,
                                              secondCargoIsArty ? ARTY_MAX_R : 1,
                                              true, !secondCargoIsArty);
                kC1.carrier = 0;
                KnownUnit kC2 = makeKnownUnit(TR2_POS, 0, TANK_MOVE, 1, 1, true, true);
                kC2.carrier = includeSecondTank ? 1 : NO_UNIT;
                KnownUnit kCap = makeKnownUnit(TR3_POS, 0, CAP_MOVE, 1, 1, true, true);
                kCap.carrier = 2;
                kCap.canCapture = true;
                kCap.captureRate = UNIT_HP_STEPS;
                KnownUnit kG1 = makeKnownUnit(GUARD1_POS, 1, TANK_MOVE, 1, 1, true, true);
                KnownUnit kG2 = makeKnownUnit(GUARD2_POS, 1, TANK_MOVE, 1, 1, true, true);
                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(
                    CV_W, CV_H, {kTr1, kTr2, kTr3, kC1, kC2, kCap, kG1, kG2});

                std::vector<CandidateBundle> tr1Cands{makePosBundle(0, TR1_POS, TR1_POS, LANDER_COST, FULL_HP)};
                std::vector<CandidateBundle> tr2Cands{makePosBundle(1, TR2_POS, TR2_POS, LANDER_COST, FULL_HP)};
                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {
                    {ID_TR1, TR1_POS}, {ID_TR2, TR2_POS}, {ID_TR3, TR3_POS},
                    {NO_UNIT, INVALID_TILE}, {NO_UNIT, INVALID_TILE}, {NO_UNIT, INVALID_TILE},
                    {ID_G1, GUARD1_POS}, {ID_G2, GUARD2_POS},
                };
                in.actors = {{0, ID_TR1, tr1Cands}, {1, ID_TR2, tr2Cands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_TR1, tr1Cands[0]));
                tp.claimDestination(a0, TR1_POS);
                const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_TR2, tr2Cands[0]));
                tp.claimDestination(a1, TR2_POS);
                const std::vector<MasterActorSelection> sel{
                    {ID_TR1, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                    {ID_TR2, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                };
                const auto ord = tp.executionOrder().order;
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = static_cast<std::uint64_t>(SESS_CV + sessOff), .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                });
                if (!built.problem)
                    return -1;
                const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = CV_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                    .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                    .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                });
                const ReplyBoard board{.width = CV_W, .height = CV_H, .combat = locPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                loc.workLeft = &work;
                UnifiedTeamEvaluator eval(*built.problem, know, field, props, loc, board, 1, work, dummyHq, dummySlots);
                return eval.evaluate(std::array<int, 2>{0, 0}).transportValue;
            };

            constexpr int SESS_OFF_CONVOY = 1;
            constexpr int SESS_OFF_ARTY_SOLO = 2;
            constexpr int SESS_OFF_ARTY_CONVOY = 3;
            const MilliFunds soloTankTr = evalConvoyTransport(false, false, 0);
            const MilliFunds twoLanderConvoyTr = evalConvoyTransport(true, false, SESS_OFF_CONVOY);
            const MilliFunds soloArtyTr = evalConvoyTransport(false, true, SESS_OFF_ARTY_SOLO);
            const MilliFunds artyWithTankConvoyTr = evalConvoyTransport(true, true, SESS_OFF_ARTY_CONVOY);
            expect(soloTankTr > 0 && twoLanderConvoyTr > soloTankTr,
                   "Phase D 14d-3 (#282): 2-Lander Tank convoy unlocks strictly higher guarded beachhead value via S_convoy pooling");
            expect(artyWithTankConvoyTr > soloArtyTr,
                   "Phase D 14d-3 (#283): companion Tank Lander melee screen unlocks Artillery convoy beachhead value");
        }

        // 14d-4 (Channel City Day 3 fix): Passenger ACTION_LOAD vacating Harbor does not falsely block Harbor production.
        {
            constexpr int CC_W = 5;
            constexpr int CC_H = 3;
            constexpr int SESS_CC = 9453;
            constexpr int ID_BB = 45301;
            constexpr int ID_INF = 45302;
            constexpr int BOAT_MOVE = 7;
            constexpr MilliFunds BOAT_COST = 7'500'000;
            constexpr MilliFunds LANDER_COST = 12'000'000;
            constexpr MilliFunds FUNDS_CC = 12'000'000;
            constexpr int RAW_HARBOR_INC = 1000;
            constexpr TilePoint HARBOR_TILE{1, 1};
            constexpr TilePoint INF_ORIG{1, 0};
            constexpr TilePoint BOAT_SAIL{3, 1};
            constexpr TilePoint ISLAND_TOWN{4, 1};

            MobilityCostGrid landGrid(CC_W, CC_H);
            MobilityCostGrid seaGrid(CC_W, CC_H);
            for (int y = 0; y < CC_H; ++y)
            {
                for (int x = 0; x < CC_W; ++x)
                {
                    landGrid.setTileCost(x, y, (x <= 1 || x == ISLAND_TOWN.x) ? 1 : IMPASSABLE_COST);
                    seaGrid.setTileCost(x, y, (y >= 1 && x >= 1) ? 1 : IMPASSABLE_COST);
                }
            }

            PropertyFacts harborProp;
            harborProp.buildingIndex = 0;
            harborProp.x = HARBOR_TILE.x;
            harborProp.y = HARBOR_TILE.y;
            harborProp.buildingId = QStringLiteral("HARBOUR");
            harborProp.ownerId = 0;
            harborProp.visible = true;
            harborProp.canProduce = true;
            harborProp.capturable = true;
            harborProp.baseIncome = RAW_HARBOR_INC;
            harborProp.incomePerTurn = RAW_HARBOR_INC;
            harborProp.rawIncomePerTurn = RAW_HARBOR_INC;

            PropertyFacts townProp;
            townProp.buildingIndex = 1;
            townProp.x = ISLAND_TOWN.x;
            townProp.y = ISLAND_TOWN.y;
            townProp.buildingId = QStringLiteral("TOWN");
            townProp.ownerId = -1;
            townProp.visible = true;
            townProp.capturable = true;
            townProp.baseIncome = RAW_HARBOR_INC;
            townProp.incomePerTurn = RAW_HARBOR_INC;
            townProp.rawIncomePerTurn = RAW_HARBOR_INC;
            const std::vector<PropertyFacts> props = {harborProp, townProp};

            constexpr MilliFunds MILLI_SCALE = 1000;
            ProductionModelInput prodInp;
            prodInp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
            prodInp.width = CC_W;
            prodInp.height = CC_H;
            prodInp.horizonTurns = DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
            prodInp.capturePointsToCapture = UNIT_HP_STEPS * 2;
            prodInp.currentFunds = FUNDS_CC;
            prodInp.nextTurnIncome = RAW_HARBOR_INC * MILLI_SCALE;
            prodInp.grids = {landGrid, seaGrid};

            ProductionUnitTemplate infTmpl;
            infTmpl.unitId = QStringLiteral("UNIT_CAP");
            infTmpl.cost = INF_COST;
            infTmpl.movementPoints = CAP_MOVE;
            infTmpl.gridId = 0;
            infTmpl.canCapture = true;
            infTmpl.captureRate = UNIT_HP_STEPS;

            ProductionUnitTemplate trTmpl;
            trTmpl.unitId = QStringLiteral("UNIT_FERRY");
            trTmpl.cost = LANDER_COST;
            trTmpl.movementPoints = BOAT_MOVE;
            trTmpl.gridId = 1;
            trTmpl.isTransporter = true;
            trTmpl.loadingPlace = 2;
            trTmpl.transportableTemplateIndices = {0};
            prodInp.templates = {infTmpl, trTmpl};

            UnifiedProductionSite site;
            site.tile = HARBOR_TILE;
            site.owner = OwnerSign::Ours;
            site.buildableTemplateIndices = {1};
            prodInp.sites = {site};

            ProductionCapturableProperty pTown;
            pTown.tile = ISLAND_TOWN;
            pTown.owner = OwnerSign::Neutral;
            pTown.income = RAW_HARBOR_INC * MILLI_SCALE;
            pTown.claimedTurn = DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
            prodInp.properties = {pTown};

            ProductionFriendlyPassenger fc;
            fc.tile = INF_ORIG;
            fc.gridId = 0;
            fc.movementPoints = CAP_MOVE;
            fc.canCapture = true;
            fc.captureRate = UNIT_HP_STEPS;
            fc.liveCapital = INF_COST;
            fc.templateIndex = 0;
            prodInp.friendlyPassengers = {fc};

            UnifiedProductionModel prodModel(prodInp);

            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & loc = *locPtr;
            loc.width = CC_W;
            loc.height = CC_H;
            loc.grids = {landGrid, seaGrid};

            CombatPawn pBoat = makePawn(ID_BB, HARBOR_TILE, BOAT_MOVE, BOAT_COST, false);
            pBoat.grid = 1;
            pBoat.travelGrid = 1;
            pBoat.hasNativeWeapon = false;
            pBoat.loadingPlace = 2;
            pBoat.transportCapacity = true;
            pBoat.compatiblePassengerKis = {1};

            CombatPawn pInf = makePawn(ID_INF, INF_ORIG, CAP_MOVE, INF_COST, false);
            pInf.grid = 0;
            pInf.travelGrid = 0;
            pInf.capper = true;
            loc.units = {pBoat, pInf};
            loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
            loc.weapon = [](int, int, int) { return 0.0; };
            loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };

            KnownUnit kBoat = makeKnownUnit(HARBOR_TILE, 0, BOAT_MOVE, 0, 0, false, false);
            KnownUnit kInf = makeKnownUnit(INF_ORIG, 0, CAP_MOVE, 1, 1, true, true);
            kInf.canCapture = true;
            kInf.captureRate = UNIT_HP_STEPS;
            const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(CC_W, CC_H, {kBoat, kInf});

            CandidateBundle boatWait = makePosBundle(0, HARBOR_TILE, HARBOR_TILE, BOAT_COST, FULL_HP);
            CandidateBundle boatSail = makePosBundle(0, HARBOR_TILE, BOAT_SAIL, BOAT_COST, FULL_HP);
            CandidateBundle infWait = makePosBundle(1, INF_ORIG, INF_ORIG, INF_COST, FULL_HP);
            CandidateBundle infLoad = makePosBundle(1, INF_ORIG, HARBOR_TILE, INF_COST, FULL_HP);
            {
                ServiceFacts sf;
                sf.partnerUnitId = 0;
                sf.serviceKind = ServiceActionKind::Load;
                sf.transportSlotsAvailable = 2;
                infLoad.bundle.components.push_back(serviceComponent(sf));
            }
            std::vector<CandidateBundle> boatCands{boatWait, boatSail};
            std::vector<CandidateBundle> infCands{infWait, infLoad};
            AssignmentInput in;
            in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            in.unitLinks = {{ID_BB, HARBOR_TILE}, {ID_INF, INF_ORIG}};
            in.actors = {{0, ID_BB, boatCands}, {1, ID_INF, infCands}};
            TurnPlan tp;
            const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_BB, boatCands[0]));
            tp.claimDestination(a0, HARBOR_TILE);
            const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_INF, infCands[0]));
            tp.claimDestination(a1, INF_ORIG);
            const std::vector<MasterActorSelection> sel{
                {ID_BB, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {ID_INF, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
            };
            const auto ord = tp.executionOrder().order;
            const auto built = buildMasterAssignmentProblem(in, {
                .sessionIdentity = SESS_CC, .selections = sel,
                .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
            });
            expect(built.problem.has_value(), "Phase D 14d-4: Harbor ACTION_LOAD problem builds");
            if (built.problem)
            {
                const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = CC_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                    .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                    .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                });
                const ReplyBoard board{.width = CC_W, .height = CC_H, .combat = locPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                loc.workLeft = &work;
                UnifiedTeamEvaluator eval(*built.problem, know, field, props, loc, board, 1, work, dummyHq, dummySlots, &prodModel);
                const auto scBlocked = eval.evaluate(std::array<int, 2>{0, 0});
                const auto scEmptySail = eval.evaluate(std::array<int, 2>{1, 0});
                const auto scLoadSail = eval.evaluate(std::array<int, 2>{1, 1});
                expect(scBlocked.valid && scEmptySail.valid && scLoadSail.valid &&
                           scBlocked.factoryValue == 0 &&
                           scEmptySail.factoryValue > 0 &&
                           scLoadSail.factoryValue == scEmptySail.factoryValue,
                       "Phase D 14d-4 (Channel City): ACTION_LOAD + sail keeps Harbor open for full factoryValue");
            }
        }

        // 14d-5 (#271): Sequential-kill fallback in breakthroughDepsMetBest unlocks capture when solo damageSteps sum to 9 < 10.
        {
            constexpr int BK_W = 5;
            constexpr int BK_H = 3;
            constexpr int SESS_BK = 9454;
            constexpr int ID_S1 = 45401;
            constexpr int ID_S2 = 45402;
            constexpr int ID_CAP = 45403;
            constexpr int ID_E = 45404;
            constexpr int KI_E = 3;
            constexpr int SOLO_DMG_S1 = 5;
            constexpr int SOLO_DMG_S2 = 4;
            constexpr double SEQ_DMG_FIRST = 55.0;
            constexpr double SEQ_DMG_SECOND_DROP = 60.0;
            constexpr int RAW_TOWN_INC = 1000;
            constexpr MilliFunds MILLI_SCALE = 1000;
            constexpr TilePoint S1_POS{1, 0};
            constexpr TilePoint S2_POS{2, 1};
            constexpr TilePoint CAP_ORIG{3, 0};
            constexpr TilePoint TOWN_TILE{2, 0};

            MobilityCostGrid openGrid(BK_W, BK_H);
            for (int y = 0; y < BK_H; ++y)
                for (int x = 0; x < BK_W; ++x)
                    openGrid.setTileCost(x, y, 1);

            PropertyFacts townProp;
            townProp.buildingIndex = 0;
            townProp.x = TOWN_TILE.x;
            townProp.y = TOWN_TILE.y;
            townProp.buildingId = QStringLiteral("TOWN");
            townProp.ownerId = -1;
            townProp.visible = true;
            townProp.capturable = true;
            townProp.baseIncome = RAW_TOWN_INC;
            townProp.incomePerTurn = RAW_TOWN_INC;
            townProp.rawIncomePerTurn = RAW_TOWN_INC;
            const std::vector<PropertyFacts> props = {townProp};

            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & loc = *locPtr;
            loc.width = BK_W;
            loc.height = BK_H;
            loc.grids = {openGrid};
            loc.units = {
                makePawn(ID_S1, S1_POS, TANK_MOVE, TANK_COST, false),
                makePawn(ID_S2, S2_POS, TANK_MOVE, TANK_COST, false),
                makePawn(ID_CAP, CAP_ORIG, CAP_MOVE, INF_COST, false),
                makePawn(ID_E, TOWN_TILE, CAP_MOVE, INF_COST, true),
            };
            loc.units[2].capper = true;
            loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
            loc.weapon = [](int atk, int def, int dist) -> double {
                if (dist != 1 || atk == def)
                    return 0.0;
                if ((atk == 0 || atk == 1) && def == KI_E)
                    return SEQ_DMG_FIRST;
                return 0.0;
            };
            // Sequential defense-star drop: first shot leaves 4.5 HP, second shot finishes the remaining HP to 0.0.
            loc.ownFire = [](int att, TilePoint, int def, double, double defHp, std::array<int, 2>) -> OwnFireReport {
                if (def != KI_E || (att != 0 && att != 1))
                    return OwnFireReport{};
                const double dmg = defHp >= FULL_HP ? SEQ_DMG_FIRST : SEQ_DMG_SECOND_DROP;
                return OwnFireReport{.damage = dmg, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
            };

            KnownUnit kS1 = makeKnownUnit(S1_POS, 0, TANK_MOVE, 1, 1, true, true);
            KnownUnit kS2 = makeKnownUnit(S2_POS, 0, TANK_MOVE, 1, 1, true, true);
            KnownUnit kCap = makeKnownUnit(CAP_ORIG, 0, CAP_MOVE, 1, 1, true, true);
            kCap.canCapture = true;
            kCap.captureRate = UNIT_HP_STEPS;
            KnownUnit kE = makeKnownUnit(TOWN_TILE, 1, CAP_MOVE, 1, 1, true, true);
            const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(BK_W, BK_H, {kS1, kS2, kCap, kE});

            CandidateBundle s1Wait = makePosBundle(0, S1_POS, S1_POS, TANK_COST, FULL_HP);
            CandidateBundle s1Fire = makePosBundle(0, S1_POS, S1_POS, TANK_COST, FULL_HP);
            {
                FireFacts ff;
                ff.targetUnitId = KI_E;
                ff.targetTile = TOWN_TILE;
                ff.targetReplacementCost = INF_COST;
                ff.targetHpSteps = UNIT_HP_STEPS;
                ff.targetRealHp = FULL_HP;
                ff.damageSteps = SOLO_DMG_S1;
                ff.counterSteps = 0;
                ff.isolated = OwnFireReport{.damage = SEQ_DMG_FIRST, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                s1Fire.bundle.components.push_back(fireComponent(ff));
            }
            CandidateBundle s2Wait = makePosBundle(1, S2_POS, S2_POS, TANK_COST, FULL_HP);
            CandidateBundle s2Fire = makePosBundle(1, S2_POS, S2_POS, TANK_COST, FULL_HP);
            {
                FireFacts ff;
                ff.targetUnitId = KI_E;
                ff.targetTile = TOWN_TILE;
                ff.targetReplacementCost = INF_COST;
                ff.targetHpSteps = UNIT_HP_STEPS;
                ff.targetRealHp = FULL_HP;
                ff.damageSteps = SOLO_DMG_S2;
                ff.counterSteps = 0;
                ff.isolated = OwnFireReport{.damage = SEQ_DMG_FIRST, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                s2Fire.bundle.components.push_back(fireComponent(ff));
            }
            CandidateBundle capWait = makePosBundle(2, CAP_ORIG, CAP_ORIG, INF_COST, FULL_HP);
            CandidateBundle capMove = makePosBundle(2, CAP_ORIG, TOWN_TILE, INF_COST, FULL_HP);
            {
                CaptureFacts cf;
                cf.income = PropertyIncome{RAW_TOWN_INC * MILLI_SCALE, 0};
                cf.ownerBefore = OwnerSign::Neutral;
                cf.ownerAfter = OwnerSign::Ours;
                cf.turnsUntilOwned = 1;
                capMove.bundle.components.push_back(captureComponent(cf));
                capMove.requiredKilledEnemyIds.push_back(ID_E);
                capMove.requiredKilledKnowledgeIndices.push_back(KI_E);
            }
            std::vector<CandidateBundle> s1Cands{s1Wait, s1Fire};
            std::vector<CandidateBundle> s2Cands{s2Wait, s2Fire};
            std::vector<CandidateBundle> capCands{capWait, capMove};
            AssignmentInput in;
            in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            in.unitLinks = {{ID_S1, S1_POS}, {ID_S2, S2_POS}, {ID_CAP, CAP_ORIG}, {ID_E, TOWN_TILE}};
            in.actors = {{0, ID_S1, s1Cands}, {1, ID_S2, s2Cands}, {2, ID_CAP, capCands}};
            TurnPlan tp;
            const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_S1, s1Cands[0]));
            tp.claimDestination(a0, S1_POS);
            const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_S2, s2Cands[0]));
            tp.claimDestination(a1, S2_POS);
            const auto a2 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_CAP, capCands[0]));
            tp.claimDestination(a2, CAP_ORIG);
            const std::vector<MasterActorSelection> sel{
                {ID_S1, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {ID_S2, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {ID_CAP, a2, 0, MasterActorRole::Mutable, 0},
            };
            const auto ord = tp.executionOrder().order;
            const auto built = buildMasterAssignmentProblem(in, {
                .sessionIdentity = SESS_BK, .selections = sel,
                .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
            });
            expect(built.problem.has_value(), "Phase D 14d-5: Sequential-kill breakthrough problem builds");
            if (built.problem)
            {
                const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = BK_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                    .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                    .rowX = CAP_ORIG.x, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                    .columns = {{TOWN_TILE.x, RAW_TOWN_INC * MILLI_SCALE, OwnerSign::Neutral}},
                });
                const ReplyBoard board{.width = BK_W, .height = BK_H, .combat = locPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                loc.workLeft = &work;
                const std::vector<int> start{1, 1, 0};
                const std::vector<int> emptyFixed;
                const auto res = optimizeUnifiedTeam(
                    *built.problem, know, field, props, loc, board, start, emptyFixed, 1, work, dummyHq, dummySlots, allowAll);
                constexpr std::size_t BK_ACTORS = 3;
                expect(res.bestScore.valid && res.bestTeam.size() == BK_ACTORS &&
                           res.bestTeam[0] == 1 && res.bestTeam[1] == 1 && res.bestTeam[2] == 1,
                       "Phase D 14d-5 (#271): sequential-kill fallback unlocks capper breakthrough onto (2,0) despite 5+4=9 solo damageSteps");
            }
        }

        // 14d-6 (#250 Part 4): Symmetric amphibious evacuation off an overrun island (1:1 ally/enemy parity).
        {
            constexpr int EV_W = 16;
            constexpr int EV_H = 3;
            constexpr int SESS_EV = 9455;
            constexpr int TR_MOVE = 6;
            constexpr int MD_MOVE = TANK_MOVE;
            constexpr MilliFunds LANDER_COST = 12'000'000;
            constexpr int ISLAND_B_MAX_X = 2;
            constexpr int PORT_X = 4;
            constexpr int MD_X = 13;
            constexpr TilePoint INF_ISLAND_B{0, 1};
            constexpr TilePoint PORT_TILE{PORT_X, 1};
            constexpr TilePoint TANK_ISLAND_A{PORT_X + 1, 1};
            constexpr TilePoint MD1_POS{MD_X, 0};
            constexpr TilePoint MD2_POS{MD_X, 1};
            constexpr TilePoint MD3_POS{MD_X, 2};
            constexpr int ID_TR = 45501;
            constexpr int ID_TANK = 45502;
            constexpr int ID_INF_B = 45503;
            constexpr int ID_MD1 = 45504;
            constexpr int ID_MD2 = 45505;
            constexpr int ID_MD3 = 45506;
            constexpr int KI_MD_FIRST = 3;

            MobilityCostGrid landGrid(EV_W, EV_H);
            MobilityCostGrid seaGrid(EV_W, EV_H);
            for (int y = 0; y < EV_H; ++y)
            {
                for (int x = 0; x < EV_W; ++x)
                {
                    const bool onLand = x <= ISLAND_B_MAX_X || x >= PORT_X;
                    const bool onSea = (x >= ISLAND_B_MAX_X && x < PORT_X) ||
                        (x == PORT_TILE.x && y == PORT_TILE.y);
                    landGrid.setTileCost(x, y, onLand ? 1 : IMPASSABLE_COST);
                    seaGrid.setTileCost(x, y, onSea ? 1 : IMPASSABLE_COST);
                }
            }

            const auto evalEvacMirror = [&](bool enemySide, bool includeOverrun, int sessOff) -> MilliFunds {
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = EV_W;
                loc.height = EV_H;
                loc.grids = {landGrid, seaGrid};

                CombatPawn pTr = makePawn(ID_TR, PORT_TILE, TR_MOVE, LANDER_COST, enemySide);
                pTr.grid = 1;
                pTr.travelGrid = 1;
                pTr.hasNativeWeapon = false;
                pTr.loadingPlace = 2;
                pTr.transportCapacity = true;
                pTr.compatiblePassengerKis = {1};

                CombatPawn pTank = makePawn(ID_TANK, TANK_ISLAND_A, TANK_MOVE, TANK_COST, enemySide);
                pTank.grid = 0;
                pTank.travelGrid = 0;
                pTank.hasNativeWeapon = true;

                CombatPawn pInfB = makePawn(ID_INF_B, INF_ISLAND_B, CAP_MOVE, INF_COST, !enemySide);
                pInfB.grid = 0;
                pInfB.travelGrid = 0;
                pInfB.capper = true;
                pInfB.hasNativeWeapon = true;

                loc.units = {pTr, pTank, pInfB};
                std::vector<KnownUnit> knownUnits{
                    makeKnownUnit(PORT_TILE, enemySide ? 1 : 0, TR_MOVE, 0, 0, false, false),
                    makeKnownUnit(TANK_ISLAND_A, enemySide ? 1 : 0, TANK_MOVE, 1, 1, true, true),
                    makeKnownUnit(INF_ISLAND_B, enemySide ? 0 : 1, CAP_MOVE, 1, 1, true, true),
                };
                if (includeOverrun)
                {
                    const std::array<std::pair<int, TilePoint>, KI_MD_FIRST> mds{{
                        {ID_MD1, MD1_POS}, {ID_MD2, MD2_POS}, {ID_MD3, MD3_POS},
                    }};
                    for (const auto & [mId, mPos] : mds)
                    {
                        CombatPawn pMd = makePawn(mId, mPos, MD_MOVE, MD_COST, !enemySide);
                        pMd.grid = 0;
                        pMd.travelGrid = 0;
                        pMd.hasNativeWeapon = true;
                        loc.units.push_back(pMd);
                        knownUnits.push_back(makeKnownUnit(mPos, enemySide ? 0 : 1, MD_MOVE, 1, 1, true, true));
                    }
                }

                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [&](int atk, int def, int dist) -> double {
                    if (dist != 1 || atk == def)
                        return 0.0;
                    if (atk == 1 && def == 2)
                        return TANK_VS_INF;
                    if (atk == 2 && def == 1)
                        return INF_VS_TANK;
                    if (atk >= KI_MD_FIRST && def == 1)
                        return MD_VS_TANK;
                    if (atk == 1 && def >= KI_MD_FIRST)
                        return TANK_VS_MD;
                    return 0.0;
                };
                loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };

                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(EV_W, EV_H, knownUnits);

                // In the enemy mirror, give the friendly Infantry on Island B a dummy wait actor so the problem is non-empty.
                const int actKi = enemySide ? 2 : 0;
                const int actId = enemySide ? ID_INF_B : ID_TR;
                const TilePoint actPos = enemySide ? INF_ISLAND_B : PORT_TILE;
                const MilliFunds actCost = enemySide ? INF_COST : LANDER_COST;
                std::vector<CandidateBundle> actCands{makePosBundle(actKi, actPos, actPos, actCost, FULL_HP)};
                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{ID_TR, PORT_TILE}, {ID_TANK, TANK_ISLAND_A}, {ID_INF_B, INF_ISLAND_B}};
                if (includeOverrun)
                {
                    in.unitLinks.push_back({ID_MD1, MD1_POS});
                    in.unitLinks.push_back({ID_MD2, MD2_POS});
                    in.unitLinks.push_back({ID_MD3, MD3_POS});
                }
                in.actors = {{actKi, actId, actCands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, actId, actCands[0]));
                tp.claimDestination(a0, actPos);
                const std::vector<MasterActorSelection> sel{{actId, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
                const auto ord = tp.executionOrder().order;
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = static_cast<std::uint64_t>(SESS_EV + sessOff), .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                });
                if (!built.problem)
                    return 0;
                const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = EV_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                    .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                    .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                });
                const ReplyBoard board{.width = EV_W, .height = EV_H, .combat = locPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                loc.workLeft = &work;
                UnifiedTeamEvaluator eval(*built.problem, know, field, {}, loc, board, 1, work, dummyHq, dummySlots);
                return eval.evaluate(std::array<int, 1>{0}).transportValue;
            };

            constexpr int SESS_OFF_F_OVR = 1;
            constexpr int SESS_OFF_E_BASE = 2;
            constexpr int SESS_OFF_E_OVR = 3;
            const MilliFunds friendlyBaseTr = evalEvacMirror(false, false, 0);
            const MilliFunds friendlyOverrunTr = evalEvacMirror(false, true, SESS_OFF_F_OVR);
            const MilliFunds enemyBaseTr = evalEvacMirror(true, false, SESS_OFF_E_BASE);
            const MilliFunds enemyOverrunTr = evalEvacMirror(true, true, SESS_OFF_E_OVR);
            const MilliFunds friendlyEvacDelta = friendlyOverrunTr - friendlyBaseTr;
            const MilliFunds enemyEvacDelta = -(enemyOverrunTr - enemyBaseTr);
            expect(friendlyEvacDelta > 0 && enemyEvacDelta > 0 &&
                       friendlyOverrunTr == -enemyOverrunTr &&
                       friendlyEvacDelta == enemyEvacDelta,
                   "Phase D 14d-6 (#250 Part 4): amphibious evacuation off overrun island earns positive conserved savings with exact 1:1 ally/enemy mirror parity");
        }

        // v56_e (#322): > 50 actor eval budget preserves cliff while guaranteeing >= actorCount * UNIFIED_MIN_EVALS_PER_ACTOR.
        {
            constexpr int AT_PIVOT = UNIFIED_DIMINISHING_ACTOR_PIVOT;
            constexpr int OVER_PIVOT = UNIFIED_DIMINISHING_ACTOR_PIVOT + 1;
            constexpr int HUGE_ARMY = 300;
            const int bPivot = unifiedDynamicEvalBudget(AT_PIVOT);
            const int bOver = unifiedDynamicEvalBudget(OVER_PIVOT);
            const int bHuge = unifiedDynamicEvalBudget(HUGE_ARMY);
            expect(bPivot == UNIFIED_SEARCH_HARD_MAX_EVALS &&
                       bOver == UNIFIED_LARGE_ARMY_MAX_EVALS &&
                       bHuge >= HUGE_ARMY * UNIFIED_MIN_EVALS_PER_ACTOR &&
                       bHuge > UNIFIED_LARGE_ARMY_MAX_EVALS,
                   "v56_e (#322): unifiedDynamicEvalBudget keeps >50 cliff and guarantees per-actor eval floor for huge armies");
        }

        // v56_a (#345/#351): Symmetric Infantry does not mass-block/abandon 10cp capture, and wounded Recon never suicides for fake stock unblock.
        {
            constexpr int CF_W = 18;
            constexpr int CF_H = 5;
            constexpr int SESS_SYM = 9461;
            constexpr int SESS_REC = 9462;
            constexpr int ID_F0 = 46101;
            constexpr int ID_F1 = 46102;
            constexpr int ID_E0 = 46103;
            constexpr int ID_E1 = 46104;
            constexpr int ID_E2 = 46105;
            constexpr double INF_VS_INF = 55.0;
            constexpr int RECON_MOVE = 8;
            constexpr MilliFunds RECON_COST = 4'000'000;
            constexpr double RECON_VS_INF = 70.0;
            constexpr double RECON_VS_TANK = 6.0;
            constexpr double TANK_VS_RECON = 85.0;
            constexpr TilePoint F0_CAP{4, 0};
            constexpr TilePoint F0_ABANDON{6, 0};
            constexpr TilePoint F1_POS{2, 0};
            constexpr TilePoint E_INF_0{15, 0};
            constexpr TilePoint E_INF_1{15, 2};
            constexpr TilePoint E_INF_2{15, 4};

            MobilityCostGrid cfGrid(CF_W, CF_H);
            for (int y = 0; y < CF_H; ++y)
                for (int x = 0; x < CF_W; ++x)
                    cfGrid.setTileCost(x, y, 1);

            {
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = CF_W;
                loc.height = CF_H;
                loc.grids = {cfGrid};

                CombatPawn pF0 = makePawn(ID_F0, F0_CAP, CAP_MOVE, INF_COST, false);
                pF0.capper = true;
                CombatPawn pF1 = makePawn(ID_F1, F1_POS, CAP_MOVE, INF_COST, false);
                pF1.capper = true;
                CombatPawn pE0 = makePawn(ID_E0, E_INF_0, CAP_MOVE, INF_COST, true);
                pE0.capper = true;
                CombatPawn pE1 = makePawn(ID_E1, E_INF_1, CAP_MOVE, INF_COST, true);
                pE1.capper = true;
                CombatPawn pE2 = makePawn(ID_E2, E_INF_2, CAP_MOVE, INF_COST, true);
                pE2.capper = true;
                loc.units = {pF0, pF1, pE0, pE1, pE2};
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [](int atk, int def, int dist) -> double {
                    return (atk != def && dist == 1) ? INF_VS_INF : 0.0;
                };
                loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };

                KnownUnit kF0 = makeKnownUnit(F0_CAP, 0, CAP_MOVE, 1, 1, true, true);
                kF0.canCapture = true;
                kF0.captureRate = UNIT_HP_STEPS;
                kF0.capturePoints = UNIT_HP_STEPS;
                KnownUnit kF1 = makeKnownUnit(F1_POS, 0, CAP_MOVE, 1, 1, true, true);
                kF1.canCapture = true;
                kF1.captureRate = UNIT_HP_STEPS;
                KnownUnit kE0 = makeKnownUnit(E_INF_0, 1, CAP_MOVE, 1, 1, true, true);
                kE0.canCapture = true;
                kE0.captureRate = UNIT_HP_STEPS;
                KnownUnit kE1 = makeKnownUnit(E_INF_1, 1, CAP_MOVE, 1, 1, true, true);
                kE1.canCapture = true;
                kE1.captureRate = UNIT_HP_STEPS;
                KnownUnit kE2 = makeKnownUnit(E_INF_2, 1, CAP_MOVE, 1, 1, true, true);
                kE2.canCapture = true;
                kE2.captureRate = UNIT_HP_STEPS;
                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(CF_W, CF_H, {kF0, kF1, kE0, kE1, kE2});

                CandidateBundle f0Wait = makePosBundle(0, F0_CAP, F0_CAP, INF_COST, FULL_HP);
                CandidateBundle f0StayCap = makePosBundle(0, F0_CAP, F0_CAP, INF_COST, FULL_HP);
                {
                    CaptureFacts cf;
                    cf.income = {INF_COST, 0};
                    cf.ownerBefore = OwnerSign::Neutral;
                    cf.ownerAfter = OwnerSign::Ours;
                    cf.turnsUntilOwned = 0;
                    f0StayCap.bundle.components.push_back(captureComponent(cf));
                }
                CandidateBundle f0Abandon = makePosBundle(0, F0_CAP, F0_ABANDON, INF_COST, FULL_HP);
                CandidateBundle f1Wait = makePosBundle(1, F1_POS, F1_POS, INF_COST, FULL_HP);
                std::vector<CandidateBundle> f0Cands{f0Wait, f0StayCap, f0Abandon};
                std::vector<CandidateBundle> f1Cands{f1Wait};

                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{ID_F0, F0_CAP}, {ID_F1, F1_POS}, {ID_E0, E_INF_0}, {ID_E1, E_INF_1}, {ID_E2, E_INF_2}};
                in.actors = {{0, ID_F0, f0Cands}, {1, ID_F1, f1Cands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_F0, f0Cands[0]));
                tp.claimDestination(a0, F0_CAP);
                const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_F1, f1Cands[0]));
                tp.claimDestination(a1, F1_POS);
                const std::vector<MasterActorSelection> sel{
                    {ID_F0, a0, 0, MasterActorRole::Mutable, 0},
                    {ID_F1, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                };
                const auto ord = tp.executionOrder().order;
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = SESS_SYM, .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                });
                expect(built.problem.has_value(), "v56_a(a): symmetric Infantry problem builds");
                if (built.problem)
                {
                    constexpr int COL_0_X = 1;
                    constexpr int COL_1_X = 3;
                    constexpr int COL_2_X = 4;
                    constexpr int COL_3_X = 6;
                    constexpr int COL_4_X = 7;
                    const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                        .width = CF_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                        .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                        .rowX = F0_CAP.x, .carried = UNIT_HP_STEPS, .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                        .columns = {
                            {COL_0_X, INF_COST, OwnerSign::Neutral},
                            {COL_1_X, INF_COST, OwnerSign::Neutral},
                            {COL_2_X, INF_COST, OwnerSign::Neutral},
                            {COL_3_X, INF_COST, OwnerSign::Neutral},
                            {COL_4_X, INF_COST, OwnerSign::Neutral},
                        },
                    });
                    const ReplyBoard board{.width = CF_W, .height = CF_H, .combat = locPtr};
                    std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                    loc.workLeft = &work;
                    UnifiedTeamEvaluator eval(*built.problem, know, field, {}, loc, board, 1, work, dummyHq, dummySlots);
                    const UnifiedTeamScore scFinish = eval.evaluate(std::array<int, 2>{1, 0});
                    const UnifiedTeamScore scAbandon = eval.evaluate(std::array<int, 2>{2, 0});
                    ReplyPassEvaluation rp;
                    rp.actors = {
                        ReplyPassActor{.actorSlot = 0, .candidateIndex = 1, .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = UNIT_HP_STEPS},
                        ReplyPassActor{.actorSlot = 1, .candidateIndex = 0, .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = UNIT_HP_STEPS},
                    };
                    const auto blocked = eval.testComputeBlockedStockNodes(rp);
                    int blockedCount = 0;
                    for (const std::uint8_t b : blocked)
                        blockedCount += (b != 0 ? 1 : 0);
                    expect(scFinish.valid && scAbandon.valid &&
                               blockedCount == 0 &&
                               scFinish.strictlyBetterThan(scAbandon),
                           "v56_a(a) (#345): symmetric distant enemy Infantry block 0 friendly-side properties and finishing 10cp capture strictly beats abandoning");
                }
            }

            {
                constexpr TilePoint CAP_POS{4, 2};
                constexpr TilePoint REC_SAFE{5, 2};
                constexpr TilePoint REC_SUICIDE{9, 2};
                constexpr TilePoint ET0_POS{12, 2};
                constexpr TilePoint ET1_POS{13, 2};
                constexpr MilliFunds SUICIDE_EXP = -3'200'000;

                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = CF_W;
                loc.height = CF_H;
                loc.grids = {cfGrid};

                CombatPawn pCap = makePawn(ID_F0, CAP_POS, CAP_MOVE, INF_COST, false);
                pCap.capper = true;
                CombatPawn pRec = makePawn(ID_F1, REC_SAFE, RECON_MOVE, RECON_COST, false);
                CombatPawn pEt0 = makePawn(ID_E0, ET0_POS, TANK_MOVE, TANK_COST, true);
                CombatPawn pEt1 = makePawn(ID_E1, ET1_POS, TANK_MOVE, TANK_COST, true);
                loc.units = {pCap, pRec, pEt0, pEt1};
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [](int atk, int def, int dist) -> double {
                    if (atk == def || dist != 1)
                        return 0.0;
                    if (atk == 0)
                        return INF_VS_TANK;
                    if (atk == 1)
                        return def == 0 ? RECON_VS_INF : RECON_VS_TANK;
                    if (def == 0)
                        return TANK_VS_INF;
                    if (def == 1)
                        return TANK_VS_RECON;
                    return TANK_VS_TANK;
                };
                loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };

                KnownUnit kCap = makeKnownUnit(CAP_POS, 0, CAP_MOVE, 1, 1, true, true);
                kCap.canCapture = true;
                kCap.captureRate = UNIT_HP_STEPS;
                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(CF_W, CF_H, {
                    kCap,
                    makeKnownUnit(REC_SAFE, 0, RECON_MOVE, 1, 1, true, true),
                    makeKnownUnit(ET0_POS, 1, TANK_MOVE, 1, 1, true, true),
                    makeKnownUnit(ET1_POS, 1, TANK_MOVE, 1, 1, true, true),
                });

                CandidateBundle capWait = makePosBundle(0, CAP_POS, CAP_POS, INF_COST, FULL_HP);
                CandidateBundle recSafe = makePosBundle(1, REC_SAFE, REC_SAFE, RECON_COST, FULL_HP);
                CandidateBundle recSuicide = makePosBundle(1, REC_SAFE, REC_SUICIDE, RECON_COST, FULL_HP, SUICIDE_EXP, {});
                {
                    auto tf = std::make_shared<ReplyTileFacts>();
                    tf->target = REC_SUICIDE;
                    ReplyShooterFacts sh;
                    sh.slot = 0;
                    sh.shooterIndex = 2;
                    sh.tile = ET0_POS;
                    sh.dayStartHpSteps = UNIT_HP_STEPS;
                    sh.distance = 1;
                    sh.live = true;
                    sh.direct = true;
                    sh.cost = TANK_COST;
                    tf->shooters.push_back(sh);
                    auto rf = std::make_shared<ReplyFacts>();
                    rf->tile = tf;
                    rf->actorRealHp = FULL_HP;
                    rf->shots.push_back(ReplyShotBase{.rawBase = TANK_VS_RECON, .withAmmo = TANK_VS_RECON});
                    recSuicide.replyFacts = rf;
                }
                std::vector<CandidateBundle> capCands{capWait};
                std::vector<CandidateBundle> recCands{recSafe, recSuicide};

                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{ID_F0, CAP_POS}, {ID_F1, REC_SAFE}, {ID_E0, ET0_POS}, {ID_E1, ET1_POS}};
                in.actors = {{0, ID_F0, capCands}, {1, ID_F1, recCands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_F0, capCands[0]));
                tp.claimDestination(a0, CAP_POS);
                const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_F1, recCands[0]));
                tp.claimDestination(a1, REC_SAFE);
                const std::vector<MasterActorSelection> sel{
                    {ID_F0, a0, 0, MasterActorRole::Mutable, 0},
                    {ID_F1, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                };
                const auto ord = tp.executionOrder().order;
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = SESS_REC, .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                });
                expect(built.problem.has_value(), "v56_a(b): Recon non-suicide problem builds");
                if (built.problem)
                {
                    constexpr int C0_X = 6;
                    constexpr int C1_X = 7;
                    constexpr int C2_X = 8;
                    const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                        .width = CF_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                        .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                        .rowX = CAP_POS.x, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                        .columns = {
                            {C0_X, INF_COST, OwnerSign::Neutral},
                            {C1_X, INF_COST, OwnerSign::Neutral},
                            {C2_X, INF_COST, OwnerSign::Neutral},
                        },
                    });
                    const ReplyBoard board{.width = CF_W, .height = CF_H, .combat = locPtr};
                    std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                    loc.workLeft = &work;
                    UnifiedTeamEvaluator eval(*built.problem, know, field, {}, loc, board, 1, work, dummyHq, dummySlots);
                    const UnifiedTeamScore scSafe = eval.evaluate(std::array<int, 2>{0, 0});
                    const UnifiedTeamScore scSuicide = eval.evaluate(std::array<int, 2>{0, 1});
                    expect(scSafe.valid && scSuicide.valid &&
                               scSafe.strictlyBetterThan(scSuicide),
                           "v56_a(b) (#345): wounded Recon suiciding into Light Tank earns zero fake stock unblock and stays safe");
                }
            }
        }
    }
}
