#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O0,no-var-tracking,no-var-tracking-assignments")
#endif
#include "tests/coordinator_ai/v422regression_common.h"

namespace V422RegressionTests
{
    void runShard05(ExpectFn expect)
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

        // 12h. Off-map ACTION_LOAD conservation & finite geodesic clamping (Star Islands middle-island reload ping-pong regression).
        {
            constexpr int RL_W = 12;
            constexpr int RL_H = 5;
            constexpr int ROW_Y = 0;
            constexpr int SESS_RL = 9444;
            constexpr int ID_INF = 44401;
            constexpr int ID_HELI = 44402;
            constexpr int THELI_MOVE = 6;
            constexpr int UNIT_TYPE_INF = 1;
            constexpr int UNIT_TYPE_AIR = 4;
            constexpr MilliFunds THELI_COST = 5'000'000;
            constexpr int RAW_TOWN_INC = 1000;
            constexpr int ACTOR_COUNT_TWO = 2;
            constexpr int GEO_BOUND_MULTIPLIER = 10;
            constexpr TilePoint INF_POS{2, ROW_Y};
            constexpr TilePoint MID_CITY{1, ROW_Y};
            constexpr TilePoint HELI_POS{3, ROW_Y};
            constexpr TilePoint FAR_CITY{10, ROW_Y};

            MobilityCostGrid footGrid(RL_W, RL_H);
            MobilityCostGrid airGrid(RL_W, RL_H);
            for (int y = 0; y < RL_H; ++y)
            {
                for (int x = 0; x < RL_W; ++x)
                {
                    airGrid.setTileCost(x, y, 1);
                    const bool land = (x >= 1 && x <= 3) || (x >= 9 && x <= 11);
                    footGrid.setTileCost(x, y, land ? 1 : IMPASSABLE_COST);
                }
            }

            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & loc = *locPtr;
            loc.width = RL_W;
            loc.height = RL_H;
            loc.grids = {footGrid, airGrid};

            CombatPawn pInf = makePawn(ID_INF, INF_POS, CAP_MOVE, INF_COST, false);
            pInf.capper = true;
            pInf.unitType = UNIT_TYPE_INF;
            pInf.grid = 0;

            CombatPawn pHeli = makePawn(ID_HELI, HELI_POS, THELI_MOVE, THELI_COST, false);
            pHeli.unitType = UNIT_TYPE_AIR;
            pHeli.grid = 1;
            pHeli.travelGrid = 1;
            pHeli.hasNativeWeapon = false;
            pHeli.loadingPlace = 1;
            pHeli.transportCapacity = true;
            pHeli.compatiblePassengerKis = {0};

            loc.units = {pInf, pHeli};
            loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
            loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };

            KnownUnit kInf = makeKnownUnit(INF_POS, 0, CAP_MOVE, 1, 1, true, true);
            kInf.canCapture = true;
            kInf.captureRate = UNIT_HP_STEPS;
            KnownUnit kHeli = makeKnownUnit(HELI_POS, 0, THELI_MOVE, 0, 0, false, false);
            const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(RL_W, RL_H, {kInf, kHeli});

            PropertyFacts midProp;
            midProp.buildingIndex = 0;
            midProp.x = MID_CITY.x;
            midProp.y = MID_CITY.y;
            midProp.buildingId = QStringLiteral("TOWN");
            midProp.ownerId = NO_OWNER;
            midProp.visible = true;
            midProp.baseIncome = RAW_TOWN_INC;
            midProp.incomePerTurn = RAW_TOWN_INC;
            midProp.rawIncomePerTurn = RAW_TOWN_INC;
            midProp.capturable = true;

            PropertyFacts farProp;
            farProp.buildingIndex = 1;
            farProp.x = FAR_CITY.x;
            farProp.y = FAR_CITY.y;
            farProp.buildingId = QStringLiteral("TOWN");
            farProp.ownerId = NO_OWNER;
            farProp.visible = true;
            farProp.baseIncome = RAW_TOWN_INC;
            farProp.incomePerTurn = RAW_TOWN_INC;
            farProp.rawIncomePerTurn = RAW_TOWN_INC;
            farProp.capturable = true;
            const std::vector<PropertyFacts> props = {midProp, farProp};

            CandidateBundle infCapMid = makePosBundle(0, INF_POS, MID_CITY, INF_COST, FULL_HP);
            {
                CaptureFacts cf;
                cf.income = {RAW_TOWN_INC * 1000, 0};
                cf.ownerBefore = OwnerSign::Neutral;
                cf.ownerAfter = OwnerSign::Ours;
                cf.turnsUntilOwned = 1;
                infCapMid.bundle.components.push_back(captureComponent(cf));
            }
            CandidateBundle infLoadHeli = makePosBundle(0, INF_POS, HELI_POS, INF_COST, FULL_HP);
            {
                ServiceFacts sf;
                sf.serviceKind = ServiceActionKind::Load;
                sf.partnerUnitId = 1;
                sf.transportSlotsAvailable = 1;
                sf.unloadTile = INVALID_TILE;
                infLoadHeli.bundle.components.push_back(serviceComponent(sf));
            }
            CandidateBundle heliWait = makePosBundle(1, HELI_POS, HELI_POS, THELI_COST, FULL_HP);
            std::vector<CandidateBundle> infCands{infCapMid, infLoadHeli};
            std::vector<CandidateBundle> heliCands{heliWait};
            AssignmentInput in;
            in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            in.unitLinks = {{ID_INF, INF_POS}, {ID_HELI, HELI_POS}};
            in.actors = {{0, ID_INF, infCands}, {1, ID_HELI, heliCands}};
            TurnPlan tp;
            const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_INF, infCands[0]));
            tp.claimDestination(a0, MID_CITY);
            tp.claimCapture(a0, MID_CITY);
            const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_HELI, heliCands[0]));
            tp.claimDestination(a1, HELI_POS);
            const std::vector<MasterActorSelection> sel{
                {ID_INF, a0, 0, MasterActorRole::Mutable, 0},
                {ID_HELI, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
            };
            const auto ord = tp.executionOrder().order;
            const auto built = buildMasterAssignmentProblem(in, {
                .sessionIdentity = SESS_RL, .selections = sel,
                .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
            });
            expect(built.problem.has_value(), "v4.22 M3 ACTION_LOAD conservation: buildMasterAssignmentProblem succeeds");
            if (built.problem)
            {
                const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = RL_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                    .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                    .rowX = INF_POS.x, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                    .columns = {{MID_CITY.x, RAW_TOWN_INC * 1000, OwnerSign::Neutral}},
                });
                const ReplyBoard board{.width = RL_W, .height = RL_H, .combat = locPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                loc.workLeft = &work;
                UnifiedTeamEvaluator eval(*built.problem, know, field, props, loc, board, 1, work, dummyHq, dummySlots);
                const UnifiedTeamScore scCap = eval.evaluate(std::array<int, ACTOR_COUNT_TWO>{0, 0});
                const UnifiedTeamScore scLoad = eval.evaluate(std::array<int, ACTOR_COUNT_TWO>{1, 0});
                expect(scCap.valid && scLoad.valid &&
                           scLoad.postReplyStock < scCap.postReplyStock &&
                           scCap.strictlyBetterThan(scLoad) &&
                           std::abs(scCap.geodesicProgress) <= UNIFIED_GEO_UNREACHABLE_CAP * GEO_BOUND_MULTIPLIER &&
                           std::abs(scLoad.geodesicProgress) <= UNIFIED_GEO_UNREACHABLE_CAP * GEO_BOUND_MULTIPLIER,
                       "v4.22 M3 ACTION_LOAD conservation: loading off an uncaptured island removes walking postReplyStock so capturing beats reload ping-pong, and geodesicProgress stays bounded");
            }
        }

        // 12j. Non-adjacent unload timing: unloading 1 tile from HQ (within 1 Infantry move) strictly beats waiting a turn to drop directly on the HQ.
        {
            constexpr int NA_W = 8;
            constexpr int NA_H = 3;
            constexpr int ROW_Y = 0;
            constexpr int SESS_NA = 9445;
            constexpr int ID_HELI = 44501;
            constexpr int ID_INF = 44502;
            constexpr int THELI_MOVE = 6;
            constexpr int UNIT_TYPE_INF = 1;
            constexpr int UNIT_TYPE_AIR = 4;
            constexpr MilliFunds THELI_COST = 5'000'000;
            constexpr int RAW_TOWN_INC = 1000;
            constexpr TilePoint HELI_POS{1, ROW_Y};
            constexpr TilePoint UNLOAD_TILE{2, ROW_Y};
            constexpr TilePoint ENEMY_HQ{3, ROW_Y};

            MobilityCostGrid footGrid(NA_W, NA_H);
            MobilityCostGrid airGrid(NA_W, NA_H);
            for (int y = 0; y < NA_H; ++y)
            {
                for (int x = 0; x < NA_W; ++x)
                {
                    airGrid.setTileCost(x, y, 1);
                    footGrid.setTileCost(x, y, (x >= 1 && x <= 4) ? 1 : IMPASSABLE_COST);
                }
            }

            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & loc = *locPtr;
            loc.width = NA_W;
            loc.height = NA_H;
            loc.grids = {footGrid, airGrid};

            CombatPawn pHeli = makePawn(ID_HELI, HELI_POS, THELI_MOVE, THELI_COST, false);
            pHeli.unitType = UNIT_TYPE_AIR;
            pHeli.grid = 1;
            pHeli.travelGrid = 1;
            pHeli.hasNativeWeapon = false;
            pHeli.loadingPlace = 1;
            pHeli.transportCapacity = true;
            pHeli.loadedUnitCount = 1;
            pHeli.loadedCargoKis = {1};
            pHeli.loadedCargoCost = INF_COST;

            CombatPawn pInf = makePawn(ID_INF, HELI_POS, CAP_MOVE, INF_COST, false);
            pInf.present = false;
            pInf.capper = true;
            pInf.unitType = UNIT_TYPE_INF;
            pInf.grid = 0;
            pInf.carrierKnowledgeIndex = 0;
            pInf.cargoSlotIndex = 0;

            loc.units = {pHeli, pInf};
            loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
            loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };

            KnownUnit kHeli = makeKnownUnit(HELI_POS, 0, THELI_MOVE, 0, 0, false, false);
            KnownUnit kInf = makeKnownUnit(HELI_POS, 0, CAP_MOVE, 1, 1, true, true);
            kInf.carrier = 0;
            kInf.canCapture = true;
            kInf.captureRate = UNIT_HP_STEPS;
            const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(NA_W, NA_H, {kHeli, kInf});

            PropertyFacts hqProp;
            hqProp.buildingIndex = 0;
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
            const std::vector<PropertyFacts> props = {hqProp};

            CandidateBundle heliUnload = makePosBundle(0, HELI_POS, HELI_POS, THELI_COST, FULL_HP);
            {
                ServiceFacts sf;
                sf.serviceKind = ServiceActionKind::Unload;
                sf.cargoKnowledgeIndex = 1;
                sf.unloadTile = UNLOAD_TILE;
                sf.cargoSlot = 0;
                heliUnload.bundle.components.push_back(serviceComponent(sf));
            }
            CandidateBundle heliWait = makePosBundle(0, HELI_POS, HELI_POS, THELI_COST, FULL_HP);
            std::vector<CandidateBundle> heliCands{heliUnload, heliWait};
            AssignmentInput in;
            in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            in.unitLinks = {{ID_HELI, HELI_POS}, {NO_UNIT, INVALID_TILE}};
            in.actors = {{0, ID_HELI, heliCands}};
            TurnPlan tp;
            const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_HELI, heliCands[1]));
            tp.claimDestination(a0, HELI_POS);
            const std::vector<MasterActorSelection> sel{{ID_HELI, a0, 1, MasterActorRole::Mutable, NO_STOCK_ROW}};
            const auto ord = tp.executionOrder().order;
            const auto built = buildMasterAssignmentProblem(in, {
                .sessionIdentity = SESS_NA, .selections = sel,
                .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
            });
            expect(built.problem.has_value(), "v4.22 M3 non-adjacent unload: buildMasterAssignmentProblem succeeds");
            if (built.problem)
            {
                const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = NA_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                    .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                    .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                });
                const ReplyBoard board{.width = NA_W, .height = NA_H, .combat = locPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                loc.workLeft = &work;
                UnifiedTeamEvaluator eval(*built.problem, know, field, props, loc, board, 1, work, dummyHq, dummySlots);
                const UnifiedTeamScore scUnload = eval.evaluate(std::array<int, 1>{0});
                const UnifiedTeamScore scWait = eval.evaluate(std::array<int, 1>{1});
                expect(scUnload.valid && scWait.valid &&
                           scUnload.transportValue > scWait.transportValue &&
                           scUnload.strictlyBetterThan(scWait),
                       "v4.22 M3 non-adjacent unload: unloading 1 tile from HQ beats waiting a turn to drop directly on the HQ");
            }
        }

        // 13a. Phase B transport combo E0 + post-E0 surviving HP conservation (2-unit lethal Inf, 1-unit damaged Inf rate, 3-unit lethal Tank).
        {
            constexpr int CB_W = 8;
            constexpr int CB_H = 3;
            constexpr int ROW_Y = 1;
            constexpr int SESS_CB = 9501;
            constexpr int ID_TR = 45101;
            constexpr int ID_CARGO = 45102;
            constexpr int ID_E1 = 45103;
            constexpr int ID_E2 = 45104;
            constexpr int ID_E3 = 45105;
            constexpr int TR_MOVE = 6;
            constexpr int UNIT_TYPE_INF = 1;
            constexpr int UNIT_TYPE_GROUND = 2;
            constexpr int UNIT_TYPE_NAVAL = 3;
            constexpr MilliFunds TR_COST = 12'000'000;
            constexpr MilliFunds MECH_COST = 3'000'000;
            constexpr MilliFunds TANK_COST = 7'000'000;
            constexpr int RAW_TOWN_INC = 1000;
            constexpr double MECH_VS_INF = 65.0;
            constexpr double INF_VS_MECH = 25.0;
            constexpr double INF_VS_INF = 55.0;
            constexpr double E_VS_TANK = 40.0;
            constexpr double TANK_VS_E = 10.0;
            constexpr int LAND_START_X = 2;
            constexpr int BEACH_X = 1;
            constexpr int TOWN_X = 7;
            constexpr int E_MOVE = 1;
            constexpr TilePoint TR_POS{BEACH_X, ROW_Y};
            constexpr TilePoint UNLOAD_TILE{LAND_START_X, ROW_Y};
            constexpr TilePoint TOWN_TILE{TOWN_X, ROW_Y};
            constexpr TilePoint E1_POS{LAND_START_X + 1, ROW_Y};
            constexpr TilePoint E2_POS{LAND_START_X, 0};
            constexpr TilePoint E3_POS{LAND_START_X, ROW_Y + 1};

            MobilityCostGrid landGrid(CB_W, CB_H);
            MobilityCostGrid seaGrid(CB_W, CB_H);
            for (int y = 0; y < CB_H; ++y)
            {
                for (int x = 0; x < CB_W; ++x)
                {
                    landGrid.setTileCost(x, y, x >= BEACH_X ? 1 : IMPASSABLE_COST);
                    seaGrid.setTileCost(x, y, x <= BEACH_X ? 1 : IMPASSABLE_COST);
                }
            }

            PropertyFacts townProp;
            townProp.buildingIndex = 0;
            townProp.x = TOWN_TILE.x;
            townProp.y = TOWN_TILE.y;
            townProp.buildingId = QStringLiteral("TOWN");
            townProp.ownerId = -1;
            townProp.visible = true;
            townProp.baseIncome = RAW_TOWN_INC;
            townProp.incomePerTurn = RAW_TOWN_INC;
            townProp.rawIncomePerTurn = RAW_TOWN_INC;
            townProp.capturable = true;
            const std::vector<PropertyFacts> props = {townProp};

            const auto evalInfUnloadScenario = [&](int enemyCount) -> std::pair<UnifiedTeamScore, UnifiedTeamScore> {
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = CB_W;
                loc.height = CB_H;
                loc.grids = {landGrid, seaGrid};

                CombatPawn pTr = makePawn(ID_TR, TR_POS, TR_MOVE, TR_COST, false);
                pTr.unitType = UNIT_TYPE_NAVAL;
                pTr.grid = 1;
                pTr.travelGrid = 1;
                pTr.hasNativeWeapon = false;
                pTr.loadingPlace = 2;
                pTr.transportCapacity = true;
                pTr.loadedUnitCount = 1;
                pTr.loadedCargoKis = {1};
                pTr.loadedCargoCost = INF_COST;

                CombatPawn pInf = makePawn(ID_CARGO, TR_POS, CAP_MOVE, INF_COST, false);
                pInf.present = false;
                pInf.capper = true;
                pInf.unitType = UNIT_TYPE_INF;
                pInf.grid = 0;
                pInf.travelGrid = 0;
                pInf.hasNativeWeapon = true;
                pInf.carrierKnowledgeIndex = 0;
                pInf.cargoSlotIndex = 0;

                loc.units = {pTr, pInf};
                std::vector<KnownUnit> knownUnits;
                KnownUnit kTr = makeKnownUnit(TR_POS, 0, TR_MOVE, 0, 0, false, false);
                KnownUnit kInf = makeKnownUnit(TR_POS, 0, CAP_MOVE, 1, 1, true, true);
                kInf.carrier = 0;
                kInf.canCapture = true;
                kInf.captureRate = UNIT_HP_STEPS;
                knownUnits.push_back(kTr);
                knownUnits.push_back(kInf);

                if (enemyCount >= 1)
                {
                    CombatPawn pE1 = makePawn(ID_E1, E1_POS, E_MOVE, MECH_COST, true);
                    pE1.unitType = UNIT_TYPE_INF;
                    pE1.hasNativeWeapon = true;
                    loc.units.push_back(pE1);
                    knownUnits.push_back(makeKnownUnit(E1_POS, 1, E_MOVE, 1, 1, true, true));
                }
                if (enemyCount >= 2)
                {
                    CombatPawn pE2 = makePawn(ID_E2, E2_POS, E_MOVE, INF_COST, true);
                    pE2.unitType = UNIT_TYPE_INF;
                    pE2.hasNativeWeapon = true;
                    loc.units.push_back(pE2);
                    knownUnits.push_back(makeKnownUnit(E2_POS, 1, E_MOVE, 1, 1, true, true));
                }

                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [](int atk, int def, int dist) -> double {
                    if (dist != 1)
                        return -1.0;
                    if (atk == 2 && def == 1)
                        return MECH_VS_INF;
                    if (atk == 1 && def == 2)
                        return INF_VS_MECH;
                    if ((atk == 3 && def == 1) || (atk == 1 && def == 3))
                        return INF_VS_INF;
                    return -1.0;
                };
                loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };

                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(CB_W, CB_H, knownUnits);

                CandidateBundle trUnload = makePosBundle(0, TR_POS, TR_POS, TR_COST, FULL_HP);
                {
                    ServiceFacts sf;
                    sf.serviceKind = ServiceActionKind::Unload;
                    sf.cargoKnowledgeIndex = 1;
                    sf.unloadTile = UNLOAD_TILE;
                    sf.cargoSlot = 0;
                    trUnload.bundle.components.push_back(serviceComponent(sf));
                }
                CandidateBundle trWait = makePosBundle(0, TR_POS, TR_POS, TR_COST, FULL_HP);
                std::vector<CandidateBundle> trCands{trUnload, trWait};
                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{ID_TR, TR_POS}, {NO_UNIT, INVALID_TILE}};
                if (enemyCount >= 1)
                    in.unitLinks.push_back({ID_E1, E1_POS});
                if (enemyCount >= 2)
                    in.unitLinks.push_back({ID_E2, E2_POS});
                in.actors = {{0, ID_TR, trCands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_TR, trCands[1]));
                tp.claimDestination(a0, TR_POS);
                const std::vector<MasterActorSelection> sel{{ID_TR, a0, 1, MasterActorRole::Mutable, NO_STOCK_ROW}};
                const auto ord = tp.executionOrder().order;
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = static_cast<std::uint64_t>(SESS_CB + enemyCount), .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                });
                if (!built.problem)
                    return {};
                const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = CB_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                    .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                    .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                });
                const ReplyBoard board{.width = CB_W, .height = CB_H, .combat = locPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                loc.workLeft = &work;
                UnifiedTeamEvaluator eval(*built.problem, know, field, props, loc, board, 1, work, dummyHq, dummySlots);
                return {eval.evaluate(std::array<int, 1>{0}), eval.evaluate(std::array<int, 1>{1})};
            };

            const auto [scUnlSafe, scWaitSafe] = evalInfUnloadScenario(0);
            const auto [scUnlChip, scWaitChip] = evalInfUnloadScenario(1);
            const auto [scUnlCombo, scWaitCombo] = evalInfUnloadScenario(2);
            expect(scUnlCombo.valid && scWaitCombo.valid &&
                       scUnlCombo.transportValue < scWaitCombo.transportValue &&
                       scWaitCombo.strictlyBetterThan(scUnlCombo),
                   "Phase B 13a-i: unloading Infantry into lethal 2-unit E0 combo gets 0 phantom capture value and loses to waiting");
            expect(scUnlSafe.valid && scUnlChip.valid &&
                       scUnlSafe.transportValue > scUnlChip.transportValue + INF_COST,
                   "Phase B 13a-ii: unloading Infantry into single 65pct first-strike loses both E0 HP and delayed capture turns");

            // 13a-iii: Combat cargo Tank unloaded into a lethal 3-unit combo (3 x 40pct = 120pct) refuses suicide drop.
            {
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = CB_W;
                loc.height = CB_H;
                loc.grids = {landGrid, seaGrid};

                CombatPawn pTr = makePawn(ID_TR, TR_POS, TR_MOVE, TR_COST, false);
                pTr.unitType = UNIT_TYPE_NAVAL;
                pTr.grid = 1;
                pTr.travelGrid = 1;
                pTr.hasNativeWeapon = false;
                pTr.loadingPlace = 2;
                pTr.transportCapacity = true;
                pTr.loadedUnitCount = 1;
                pTr.loadedCargoKis = {1};
                pTr.loadedCargoCost = TANK_COST;

                CombatPawn pTank = makePawn(ID_CARGO, TR_POS, TR_MOVE, TANK_COST, false);
                pTank.present = false;
                pTank.capper = false;
                pTank.unitType = UNIT_TYPE_GROUND;
                pTank.grid = 0;
                pTank.travelGrid = 0;
                pTank.hasNativeWeapon = true;
                pTank.carrierKnowledgeIndex = 0;
                pTank.cargoSlotIndex = 0;

                CombatPawn pE1 = makePawn(ID_E1, E1_POS, CAP_MOVE, MECH_COST, true);
                CombatPawn pE2 = makePawn(ID_E2, E2_POS, CAP_MOVE, MECH_COST, true);
                CombatPawn pE3 = makePawn(ID_E3, E3_POS, CAP_MOVE, MECH_COST, true);
                pE1.hasNativeWeapon = true;
                pE2.hasNativeWeapon = true;
                pE3.hasNativeWeapon = true;
                loc.units = {pTr, pTank, pE1, pE2, pE3};

                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [](int atk, int def, int dist) -> double {
                    if (dist != 1)
                        return -1.0;
                    if (atk >= 2 && def == 1)
                        return E_VS_TANK;
                    if (atk == 1 && def >= 2)
                        return TANK_VS_E;
                    return -1.0;
                };
                loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };

                KnownUnit kTr = makeKnownUnit(TR_POS, 0, TR_MOVE, 0, 0, false, false);
                KnownUnit kTank = makeKnownUnit(TR_POS, 0, TR_MOVE, 1, 1, true, true);
                kTank.carrier = 0;
                KnownUnit kE1 = makeKnownUnit(E1_POS, 1, CAP_MOVE, 1, 1, true, true);
                KnownUnit kE2 = makeKnownUnit(E2_POS, 1, CAP_MOVE, 1, 1, true, true);
                KnownUnit kE3 = makeKnownUnit(E3_POS, 1, CAP_MOVE, 1, 1, true, true);
                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(CB_W, CB_H, {kTr, kTank, kE1, kE2, kE3});

                CandidateBundle trUnload = makePosBundle(0, TR_POS, TR_POS, TR_COST, FULL_HP);
                {
                    ServiceFacts sf;
                    sf.serviceKind = ServiceActionKind::Unload;
                    sf.cargoKnowledgeIndex = 1;
                    sf.unloadTile = UNLOAD_TILE;
                    sf.cargoSlot = 0;
                    trUnload.bundle.components.push_back(serviceComponent(sf));
                }
                CandidateBundle trWait = makePosBundle(0, TR_POS, TR_POS, TR_COST, FULL_HP);
                std::vector<CandidateBundle> trCands{trUnload, trWait};
                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{ID_TR, TR_POS}, {NO_UNIT, INVALID_TILE}, {ID_E1, E1_POS}, {ID_E2, E2_POS}, {ID_E3, E3_POS}};
                in.actors = {{0, ID_TR, trCands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_TR, trCands[1]));
                tp.claimDestination(a0, TR_POS);
                const std::vector<MasterActorSelection> sel{{ID_TR, a0, 1, MasterActorRole::Mutable, NO_STOCK_ROW}};
                const auto ord = tp.executionOrder().order;
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = static_cast<std::uint64_t>(SESS_CB + 2 + 1), .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                });
                expect(built.problem.has_value(), "Phase B 13a-iii: buildMasterAssignmentProblem succeeds");
                if (built.problem)
                {
                    const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                        .width = CB_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                        .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                        .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                    });
                    const ReplyBoard board{.width = CB_W, .height = CB_H, .combat = locPtr};
                    std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                    loc.workLeft = &work;
                    UnifiedTeamEvaluator eval(*built.problem, know, field, props, loc, board, 1, work, dummyHq, dummySlots);
                    const UnifiedTeamScore scUnload = eval.evaluate(std::array<int, 1>{0});
                    const UnifiedTeamScore scWait = eval.evaluate(std::array<int, 1>{1});
                    expect(scUnload.valid && scWait.valid &&
                               scUnload.transportValue < scWait.transportValue &&
                               scWait.strictlyBetterThan(scUnload),
                           "Phase B 13a-iii: unloading Tank into lethal 3-unit combo (3 x 40pct) refuses suicide drop");
                }
            }
        }

        // 13b. Phase B symmetric enemy-transport mirror: forming a lethal 2-unit E0 defender combo neutralizes enemy landing value.
        {
            constexpr int SYM_W = 8;
            constexpr int SYM_H = 3;
            constexpr int ROW_Y = 1;
            constexpr int SESS_SYM = 9515;
            constexpr int ID_F1 = 45201;
            constexpr int ID_F2 = 45202;
            constexpr int ID_ETR = 45203;
            constexpr int ID_EINF = 45204;
            constexpr int TR_MOVE = 6;
            constexpr int DEF_MOVE = 1;
            constexpr int BEACH_X = 1;
            constexpr int LAND_START_X = 2;
            constexpr int TOWN_X = 7;
            constexpr int UNIT_TYPE_INF = 1;
            constexpr int UNIT_TYPE_NAVAL = 3;
            constexpr MilliFunds TR_COST = 12'000'000;
            constexpr MilliFunds MECH_COST = 3'000'000;
            constexpr int RAW_TOWN_INC = 1000;
            constexpr double DEF_VS_INF = 60.0;
            constexpr double INF_VS_DEF = 15.0;
            constexpr TilePoint ETR_POS{BEACH_X, ROW_Y};
            constexpr TilePoint TOWN_TILE{TOWN_X, ROW_Y};
            constexpr TilePoint F1_START{LAND_START_X + 1, 0};
            constexpr TilePoint F1_WAIT{LAND_START_X + 2, 0};
            constexpr TilePoint F1_GUARD{LAND_START_X + 1, ROW_Y};
            constexpr TilePoint F2_GUARD{LAND_START_X, 0};

            MobilityCostGrid landGrid(SYM_W, SYM_H);
            MobilityCostGrid seaGrid(SYM_W, SYM_H);
            for (int y = 0; y < SYM_H; ++y)
            {
                for (int x = 0; x < SYM_W; ++x)
                {
                    landGrid.setTileCost(x, y, x >= BEACH_X ? 1 : IMPASSABLE_COST);
                    seaGrid.setTileCost(x, y, x <= BEACH_X ? 1 : IMPASSABLE_COST);
                }
            }

            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & loc = *locPtr;
            loc.width = SYM_W;
            loc.height = SYM_H;
            loc.grids = {landGrid, seaGrid};

            CombatPawn pF1 = makePawn(ID_F1, F1_START, DEF_MOVE, MECH_COST, false);
            pF1.hasNativeWeapon = true;
            CombatPawn pF2 = makePawn(ID_F2, F2_GUARD, DEF_MOVE, MECH_COST, false);
            pF2.hasNativeWeapon = true;

            CombatPawn pETr = makePawn(ID_ETR, ETR_POS, TR_MOVE, TR_COST, true);
            pETr.unitType = UNIT_TYPE_NAVAL;
            pETr.grid = 1;
            pETr.travelGrid = 1;
            pETr.hasNativeWeapon = false;
            pETr.loadingPlace = 2;
            pETr.transportCapacity = true;
            pETr.loadedUnitCount = 1;
            pETr.loadedCargoKis = {3};
            pETr.loadedCargoCost = INF_COST;

            CombatPawn pEInf = makePawn(ID_EINF, ETR_POS, CAP_MOVE, INF_COST, true);
            pEInf.present = false;
            pEInf.capper = true;
            pEInf.unitType = UNIT_TYPE_INF;
            pEInf.grid = 0;
            pEInf.travelGrid = 0;
            pEInf.hasNativeWeapon = true;
            pEInf.carrierKnowledgeIndex = 2;
            pEInf.cargoSlotIndex = 0;

            loc.units = {pF1, pF2, pETr, pEInf};
            loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
            loc.weapon = [](int atk, int def, int dist) -> double {
                if (dist != 1)
                    return -1.0;
                if ((atk == 0 || atk == 1) && def == 3)
                    return DEF_VS_INF;
                if (atk == 3 && (def == 0 || def == 1))
                    return INF_VS_DEF;
                return -1.0;
            };
            loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };

            KnownUnit kF1 = makeKnownUnit(F1_START, 0, DEF_MOVE, 1, 1, true, true);
            KnownUnit kF2 = makeKnownUnit(F2_GUARD, 0, DEF_MOVE, 1, 1, true, true);
            KnownUnit kETr = makeKnownUnit(ETR_POS, 1, TR_MOVE, 0, 0, false, false);
            KnownUnit kEInf = makeKnownUnit(ETR_POS, 1, CAP_MOVE, 1, 1, true, true);
            kEInf.carrier = 2;
            kEInf.canCapture = true;
            kEInf.captureRate = UNIT_HP_STEPS;
            const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(SYM_W, SYM_H, {kF1, kF2, kETr, kEInf});

            PropertyFacts townProp;
            townProp.buildingIndex = 0;
            townProp.x = TOWN_TILE.x;
            townProp.y = TOWN_TILE.y;
            townProp.buildingId = QStringLiteral("TOWN");
            townProp.ownerId = -1;
            townProp.visible = true;
            townProp.baseIncome = RAW_TOWN_INC;
            townProp.incomePerTurn = RAW_TOWN_INC;
            townProp.rawIncomePerTurn = RAW_TOWN_INC;
            townProp.capturable = true;
            const std::vector<PropertyFacts> props = {townProp};

            CandidateBundle f1Guard = makePosBundle(0, F1_START, F1_GUARD, MECH_COST, FULL_HP);
            CandidateBundle f1StayFar = makePosBundle(0, F1_START, F1_WAIT, MECH_COST, FULL_HP);
            std::vector<CandidateBundle> f1Cands{f1Guard, f1StayFar};
            AssignmentInput in;
            in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            in.unitLinks = {{ID_F1, F1_START}, {ID_F2, F2_GUARD}, {ID_ETR, ETR_POS}, {NO_UNIT, INVALID_TILE}};
            in.actors = {{0, ID_F1, f1Cands}};
            TurnPlan tp;
            const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_F1, f1Cands[1]));
            tp.claimDestination(a0, F1_WAIT);
            const std::vector<MasterActorSelection> sel{{ID_F1, a0, 1, MasterActorRole::Mutable, NO_STOCK_ROW}};
            const auto ord = tp.executionOrder().order;
            const auto built = buildMasterAssignmentProblem(in, {
                .sessionIdentity = SESS_SYM, .selections = sel,
                .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
            });
            expect(built.problem.has_value(), "Phase B 13b symmetric enemy transport: buildMasterAssignmentProblem succeeds");
            if (built.problem)
            {
                const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = SYM_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                    .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                    .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                });
                const ReplyBoard board{.width = SYM_W, .height = SYM_H, .combat = locPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                loc.workLeft = &work;
                UnifiedTeamEvaluator eval(*built.problem, know, field, props, loc, board, 1, work, dummyHq, dummySlots);
                const UnifiedTeamScore scGuard = eval.evaluate(std::array<int, 1>{0});
                const UnifiedTeamScore scFar = eval.evaluate(std::array<int, 1>{1});
                expect(scGuard.valid && scFar.valid &&
                           scGuard.transportValue > scFar.transportValue &&
                           scGuard.strictlyBetterThan(scFar),
                       "Phase B 13b symmetric enemy transport: completing 2-unit E0 defender combo neutralizes enemy landing value");
            }
        }

        // 13c. Phase B F1-interruptible rescue: chipping a 10/20 mid-capture enemy Mech lets standing F1 responder finish it.
        {
            constexpr int F1R_W = 8;
            constexpr int F1R_H = 3;
            constexpr int ROW_Y = 1;
            constexpr int SESS_F1R = 9525;
            constexpr int ID_CHIP = 45301;
            constexpr int ID_FINISHER = 45302;
            constexpr int ID_EMECH = 45303;
            constexpr int FIN_MIN_R = 2;
            constexpr int FIN_MAX_R = 5;
            constexpr int CHIP_DMG_STEPS = 3;
            constexpr int CHIP_COUNTER_STEPS = 6;
            constexpr double CHIP_DMG_PCT = 30.0;
            constexpr double CHIP_COUNTER_PCT = 60.0;
            constexpr double FIN_BASE_DMG = 95.0;
            constexpr MilliFunds MECH_COST = 3'000'000;
            constexpr MilliFunds FIN_COST = 28'000'000;
            constexpr int RAW_TOWN_INC = 1000;
            constexpr MilliFunds TOWN_INCOME_MILLI = 1'000'000;
            constexpr int MID_CAP_POINTS = 10;
            constexpr int KI_EMECH = 2;
            constexpr TilePoint FIN_POS{0, ROW_Y};
            constexpr TilePoint CHIP_POS{3, ROW_Y};
            constexpr TilePoint CITY_POS{4, ROW_Y};

            MobilityCostGrid landGrid(F1R_W, F1R_H);
            for (int y = 0; y < F1R_H; ++y)
                for (int x = 0; x < F1R_W; ++x)
                    landGrid.setTileCost(x, y, 1);

            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & loc = *locPtr;
            loc.width = F1R_W;
            loc.height = F1R_H;
            loc.grids = {landGrid};

            CombatPawn pChip = makePawn(ID_CHIP, CHIP_POS, CAP_MOVE, INF_COST, false);
            pChip.hasNativeWeapon = true;
            CombatPawn pFin = makePawn(ID_FINISHER, FIN_POS, CAP_MOVE, FIN_COST, false);
            pFin.hasNativeWeapon = true;
            CombatPawn pEMech = makePawn(ID_EMECH, CITY_POS, CAP_MOVE, MECH_COST, true);
            pEMech.capper = true;
            pEMech.hasNativeWeapon = true;
            loc.units = {pChip, pFin, pEMech};

            loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
            loc.weapon = [](int atk, int def, int dist) -> double {
                if (atk == 1 && def == 2 && dist >= FIN_MIN_R && dist <= FIN_MAX_R)
                    return FIN_BASE_DMG;
                return -1.0;
            };
            loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };

            KnownUnit kChip = makeKnownUnit(CHIP_POS, 0, CAP_MOVE, 1, 1, true, true);
            KnownUnit kFin = makeKnownUnit(FIN_POS, 0, CAP_MOVE, FIN_MIN_R, FIN_MAX_R, true, false);
            KnownUnit kEMech = makeKnownUnit(CITY_POS, 1, CAP_MOVE, 1, 1, true, true);
            kEMech.canCapture = true;
            kEMech.captureRate = UNIT_HP_STEPS;
            kEMech.capturePoints = MID_CAP_POINTS;
            const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(F1R_W, F1R_H, {kChip, kFin, kEMech});

            PropertyFacts ownCity;
            ownCity.buildingIndex = 0;
            ownCity.x = CITY_POS.x;
            ownCity.y = CITY_POS.y;
            ownCity.buildingId = QStringLiteral("TOWN");
            ownCity.ownerId = 0;
            ownCity.visible = true;
            ownCity.baseIncome = RAW_TOWN_INC;
            ownCity.incomePerTurn = RAW_TOWN_INC;
            ownCity.rawIncomePerTurn = RAW_TOWN_INC;
            ownCity.capturable = true;
            const std::vector<PropertyFacts> props = {ownCity};

            CandidateBundle chipFire = makePosBundle(0, CHIP_POS, CHIP_POS, INF_COST, FULL_HP);
            {
                FireFacts ff;
                ff.targetUnitId = KI_EMECH;
                ff.targetReplacementCost = MECH_COST;
                ff.targetHpSteps = UNIT_HP_STEPS;
                ff.targetRealHp = FULL_HP;
                ff.damageSteps = CHIP_DMG_STEPS;
                ff.counterSteps = CHIP_COUNTER_STEPS;
                ff.isolated = OwnFireReport{.damage = CHIP_DMG_PCT, .counter = CHIP_COUNTER_PCT, .weapon = 0, .counterWeapon = 0};
                chipFire.bundle.components.push_back(fireComponent(ff));
            }
            CandidateBundle chipWait = makePosBundle(0, CHIP_POS, CHIP_POS, INF_COST, FULL_HP);
            std::vector<CandidateBundle> chipCands{chipFire, chipWait};
            AssignmentInput in;
            in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            in.unitLinks = {{ID_CHIP, CHIP_POS}, {ID_FINISHER, FIN_POS}, {ID_EMECH, CITY_POS}};
            in.actors = {{0, ID_CHIP, chipCands}};
            TurnPlan tp;
            const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_CHIP, chipCands[1]));
            tp.claimDestination(a0, CHIP_POS);
            const std::vector<MasterActorSelection> sel{{ID_CHIP, a0, 1, MasterActorRole::Mutable, NO_STOCK_ROW}};
            const auto ord = tp.executionOrder().order;
            const auto built = buildMasterAssignmentProblem(in, {
                .sessionIdentity = SESS_F1R, .selections = sel,
                .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
            });
            expect(built.problem.has_value(), "Phase B 13c F1 rescue: buildMasterAssignmentProblem succeeds");
            if (built.problem)
            {
                const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = F1R_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                    .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                    .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                    .columns = {{CITY_POS.x, TOWN_INCOME_MILLI, OwnerSign::Ours}},
                });
                const ReplyBoard board{.width = F1R_W, .height = F1R_H, .combat = locPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                loc.workLeft = &work;
                UnifiedTeamEvaluator eval(*built.problem, know, field, props, loc, board, 1, work, dummyHq, dummySlots);
                const UnifiedTeamScore scChip = eval.evaluate(std::array<int, 1>{0});
                const UnifiedTeamScore scWait = eval.evaluate(std::array<int, 1>{1});
                expect(scChip.valid && scWait.valid &&
                           scChip.ownCaptureRisk < scWait.ownCaptureRisk &&
                           scChip.strictlyBetterThan(scWait),
                       "Phase B 13c F1 rescue: chipping 10/20 enemy Mech unlocks F1 kill rescue and beats abandoning own city");
            }
        }

        // 13d. Phase B generic zero-cheating stealth reveal-and-kill from beliefTiles (no hidden enemy unit in loc.units).
        {
            constexpr int ST_W = 8;
            constexpr int ST_H = 3;
            constexpr int ROW_Y = 1;
            constexpr int SESS_ST = 9535;
            constexpr int ID_SPOT = 45401;
            constexpr int ID_KILL = 45402;
            constexpr int KILL_MOVE = 5;
            constexpr MilliFunds KILL_COST = 18'000'000;
            constexpr MilliFunds STEALTH_COST = 20'000'000;
            constexpr double KILL_VS_STEALTH = 90.0;
            constexpr double STEALTH_COUNTER = 25.0;
            constexpr TilePoint KILL_POS{1, ROW_Y};
            constexpr TilePoint SPOT_START{2, ROW_Y};
            constexpr TilePoint SPOT_REVEAL{3, ROW_Y};
            constexpr TilePoint BELIEF_A{4, ROW_Y};
            constexpr TilePoint BELIEF_B{5, ROW_Y};

            MobilityCostGrid seaGrid(ST_W, ST_H);
            for (int y = 0; y < ST_H; ++y)
                for (int x = 0; x < ST_W; ++x)
                    seaGrid.setTileCost(x, y, 1);

            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & loc = *locPtr;
            loc.width = ST_W;
            loc.height = ST_H;
            loc.grids = {seaGrid};

            CombatPawn pSpot = makePawn(ID_SPOT, SPOT_START, CAP_MOVE, INF_COST, false);
            pSpot.hasNativeWeapon = false;
            CombatPawn pKill = makePawn(ID_KILL, KILL_POS, KILL_MOVE, KILL_COST, false);
            pKill.hasNativeWeapon = true;
            loc.units = {pSpot, pKill};

            RememberedStealthEnemy rse;
            rse.lastSeenTile = BELIEF_A;
            rse.lastSeenHp = FULL_HP;
            rse.replacementCost = STEALTH_COST;
            rse.beliefTiles = {BELIEF_A, BELIEF_B};
            rse.friendlyBaseDamage = {0.0, KILL_VS_STEALTH};
            rse.counterBaseDamage = {0.0, STEALTH_COUNTER};
            loc.rememberedStealthEnemies = {rse};

            loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
            loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };

            KnownUnit kSpot = makeKnownUnit(SPOT_START, 0, CAP_MOVE, 0, 0, false, false);
            KnownUnit kKill = makeKnownUnit(KILL_POS, 0, KILL_MOVE, 1, 1, true, true);
            const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(ST_W, ST_H, {kSpot, kKill});
            const std::vector<PropertyFacts> noProps;

            CandidateBundle spotMove = makePosBundle(0, SPOT_START, SPOT_REVEAL, INF_COST, FULL_HP);
            CandidateBundle spotWait = makePosBundle(0, SPOT_START, SPOT_START, INF_COST, FULL_HP);
            CandidateBundle killWait = makePosBundle(1, KILL_POS, KILL_POS, KILL_COST, FULL_HP);
            std::vector<CandidateBundle> spotCands{spotMove, spotWait};
            std::vector<CandidateBundle> killCands{killWait};
            AssignmentInput in;
            in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            in.unitLinks = {{ID_SPOT, SPOT_START}, {ID_KILL, KILL_POS}};
            in.actors = {{0, ID_SPOT, spotCands}, {1, ID_KILL, killCands}};
            TurnPlan tp;
            const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_SPOT, spotCands[1]));
            const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_KILL, killCands[0]));
            tp.claimDestination(a0, SPOT_START);
            tp.claimDestination(a1, KILL_POS);
            const std::vector<MasterActorSelection> sel{
                {ID_SPOT, a0, 1, MasterActorRole::Mutable, NO_STOCK_ROW},
                {ID_KILL, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
            };
            const auto ord = tp.executionOrder().order;
            const auto built = buildMasterAssignmentProblem(in, {
                .sessionIdentity = SESS_ST, .selections = sel,
                .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
            });
            expect(built.problem.has_value(), "Phase B 13d stealth reveal: buildMasterAssignmentProblem succeeds");
            if (built.problem)
            {
                const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = ST_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                    .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                    .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                });
                const ReplyBoard board{.width = ST_W, .height = ST_H, .combat = locPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                loc.workLeft = &work;
                UnifiedTeamEvaluator eval(*built.problem, know, field, noProps, loc, board, 1, work, dummyHq, dummySlots);
                const UnifiedTeamScore scReveal = eval.evaluate(std::array<int, 2>{0, 0});
                const UnifiedTeamScore scWait = eval.evaluate(std::array<int, 2>{1, 0});
                expect(scReveal.valid && scWait.valid &&
                           scReveal.worstEconomicValue > scWait.worstEconomicValue &&
                           scReveal.strictlyBetterThan(scWait),
                       "Phase B 13d stealth reveal: moving spotter adjacent to belief tile with standby killer scores positive reveal value without reading hidden state");
            }
        }
    }
}
