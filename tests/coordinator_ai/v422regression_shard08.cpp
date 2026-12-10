#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O0,no-var-tracking,no-var-tracking-assignments")
#endif
#include "tests/coordinator_ai/v422regression_common.h"

namespace V422RegressionTests
{
    void runShard08(ExpectFn expect)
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

        // v56_d (#299/#301): Universal surviving-unit landing occupancy blocking (1:1 mirror) + ProjectedProductionSpawn pad occupancy & spawnMoveTurn=2.
        {
            constexpr int CH_W = 9;
            constexpr int CH_H = 3;
            constexpr int SESS_CH = 9465;
            constexpr int ID_TR = 46501;
            constexpr int ID_CARGO = 46502;
            constexpr int ID_BLK = 46503;
            constexpr int TR_MOVE = 6;
            constexpr int APC_MOVE = 6;
            constexpr MilliFunds LANDER_COST = 12'000'000;
            constexpr MilliFunds APC_COST = 5'000'000;
            constexpr int RAW_TOWN_INC = 1000;
            constexpr TilePoint TR_POS{3, 1};
            constexpr TilePoint BEACH_TILE{5, 1};
            constexpr TilePoint OFF_BEACH{6, 0};
            constexpr TilePoint CITY_TILE{7, 1};

            MobilityCostGrid landG(CH_W, CH_H);
            MobilityCostGrid seaG(CH_W, CH_H);
            for (int y = 0; y < CH_H; ++y)
            {
                for (int x = 0; x < CH_W; ++x)
                {
                    const bool onLand = x <= 1 || x >= BEACH_TILE.x;
                    const bool onSea = y == 1 && x >= 1 && x <= BEACH_TILE.x;
                    landG.setTileCost(x, y, onLand ? 1 : IMPASSABLE_COST);
                    seaG.setTileCost(x, y, onSea ? 1 : IMPASSABLE_COST);
                }
            }

            const auto evalBeachOcc = [&](bool enemyTransport, bool occupyBeach, int sessOff) -> MilliFunds {
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = CH_W;
                loc.height = CH_H;
                loc.grids = {landG, seaG};

                CombatPawn pTr = makePawn(ID_TR, TR_POS, TR_MOVE, LANDER_COST, enemyTransport);
                pTr.grid = 1;
                pTr.travelGrid = 1;
                pTr.hasNativeWeapon = false;
                pTr.loadingPlace = 2;
                pTr.loadedUnitCount = 1;
                pTr.transportCapacity = true;
                pTr.loadedCargoKis = {1};

                CombatPawn pCargo = makePawn(ID_CARGO, INVALID_TILE, CAP_MOVE, INF_COST, enemyTransport);
                pCargo.present = false;
                pCargo.carrying = true;
                pCargo.capper = true;
                pCargo.grid = 0;
                pCargo.travelGrid = 0;

                const TilePoint blkPos = occupyBeach ? BEACH_TILE : OFF_BEACH;
                CombatPawn pBlk = makePawn(ID_BLK, blkPos, APC_MOVE, APC_COST, !enemyTransport);
                pBlk.hasNativeWeapon = false;
                pBlk.capper = false;
                loc.units = {pTr, pCargo, pBlk};
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [](int, int, int) -> double { return 0.0; };
                loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };

                const int trOwner = enemyTransport ? 1 : 0;
                const int blkOwner = enemyTransport ? 0 : 1;
                KnownUnit kCargo = makeKnownUnit(TR_POS, trOwner, CAP_MOVE, 1, 1, true, true);
                kCargo.carrier = 0;
                kCargo.canCapture = true;
                kCargo.captureRate = UNIT_HP_STEPS;
                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(CH_W, CH_H, {
                    makeKnownUnit(TR_POS, trOwner, TR_MOVE, 0, 0, false, false),
                    kCargo,
                    makeKnownUnit(blkPos, blkOwner, APC_MOVE, 0, 0, false, false),
                });

                PropertyFacts neutCity;
                neutCity.buildingIndex = 0;
                neutCity.x = CITY_TILE.x;
                neutCity.y = CITY_TILE.y;
                neutCity.buildingId = QStringLiteral("TOWN");
                neutCity.ownerId = NO_OWNER;
                neutCity.visible = true;
                neutCity.baseIncome = RAW_TOWN_INC;
                neutCity.incomePerTurn = RAW_TOWN_INC;
                neutCity.rawIncomePerTurn = RAW_TOWN_INC;
                neutCity.capturable = true;
                const std::vector<PropertyFacts> props{neutCity};

                const int actKi = enemyTransport ? 2 : 0;
                const int actId = enemyTransport ? ID_BLK : ID_TR;
                const TilePoint actPos = enemyTransport ? blkPos : TR_POS;
                const MilliFunds actCost = enemyTransport ? APC_COST : LANDER_COST;
                std::vector<CandidateBundle> actCands{makePosBundle(actKi, actPos, actPos, actCost, FULL_HP)};
                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{ID_TR, TR_POS}, {NO_UNIT, INVALID_TILE}, {ID_BLK, blkPos}};
                in.actors = {{actKi, actId, actCands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, actId, actCands[0]));
                tp.claimDestination(a0, actPos);
                const std::vector<MasterActorSelection> sel{{actId, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
                const auto ord = tp.executionOrder().order;
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = static_cast<std::uint64_t>(SESS_CH + sessOff), .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                });
                if (!built.problem)
                    return 0;
                const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = CH_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                    .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                    .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                });
                const ReplyBoard board{.width = CH_W, .height = CH_H, .combat = locPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                loc.workLeft = &work;
                UnifiedTeamEvaluator eval(*built.problem, know, field, props, loc, board, 1, work, dummyHq, dummySlots);
                return eval.evaluate(std::array<int, 1>{0}).transportValue;
            };

            constexpr int OFF_E_BLOCK = 1;
            constexpr int OFF_F_OPEN = 2;
            constexpr int OFF_F_BLOCK = 3;
            const MilliFunds eOpenTr = evalBeachOcc(true, false, 0);
            const MilliFunds eBlockTr = evalBeachOcc(true, true, OFF_E_BLOCK);
            const MilliFunds fOpenTr = evalBeachOcc(false, false, OFF_F_OPEN);
            const MilliFunds fBlockTr = evalBeachOcc(false, true, OFF_F_BLOCK);
            expect(eOpenTr < 0 && eBlockTr > eOpenTr &&
                       fOpenTr == -eOpenTr && fBlockTr == -eBlockTr,
                   "v56_d(a) (#301): unarmed surviving non-capper blocks beach landing symmetrically (1:1 ally/enemy mirror)");

            // v56_d(b): ProjectedProductionSpawn preserves spawnMoveTurn=2 immobility and pad-occupancy fields on UnifiedProductionModel.
            ProductionModelInput projIn;
            projIn.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
            projIn.width = CH_W;
            projIn.height = CH_H;
            projIn.horizonTurns = DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
            projIn.grids = {landG};
            ProjectedProductionSpawn eSpawn;
            eSpawn.siteIdx = 0;
            eSpawn.tile = CITY_TILE;
            eSpawn.ownerPlayerId = 1;
            eSpawn.unitId = QStringLiteral("LIGHT_TANK");
            eSpawn.cost = TANK_COST;
            eSpawn.gridId = 0;
            eSpawn.movementPoints = TANK_MOVE;
            eSpawn.hasWeapons = true;
            eSpawn.padOccupiedNow = false;
            eSpawn.spawnMoveTurn = 2;
            eSpawn.baseDamageVsUnitKi = {TANK_VS_INF};
            projIn.projectedEnemySpawns.push_back(eSpawn);
            ProjectedProductionSpawn ownSpawn = eSpawn;
            ownSpawn.ownerPlayerId = 0;
            ownSpawn.tile = {0, 1};
            projIn.projectedOwnSpawns.push_back(ownSpawn);
            UnifiedProductionModel projModel(projIn);
            expect(projModel.projectedEnemySpawns().size() == 1 &&
                       projModel.projectedOwnSpawns().size() == 1 &&
                       projModel.projectedEnemySpawns().front().spawnMoveTurn == 2 &&
                       projModel.projectedOwnSpawns().front().spawnMoveTurn == 2,
                   "v56_d(b) (#299): UnifiedProductionModel exposes symmetric projectedEnemySpawns and projectedOwnSpawns with spawnMoveTurn=2");
        }

        // v56_f (#303 + #328): Land APC same-turn LOAD+drive+UNLOAD (actTurn=1) and active Black Cannon hazardTiles dodge in search.
        {
            constexpr int APC_W = 12;
            constexpr int APC_H = 3;
            constexpr int SESS_APC = 9470;
            constexpr int SESS_HAZ = 9471;
            constexpr int ID_APC = 47001;
            constexpr int ID_INF = 47002;
            constexpr int ID_TANK = 47101;
            constexpr int APC_MOVE = 6;
            constexpr MilliFunds APC_COST = 5'000'000;
            constexpr int RAW_TOWN_INC = 1000;
            constexpr TilePoint INF_START{0, 0};
            constexpr TilePoint APC_START{1, 0};
            constexpr TilePoint APC_DROP_FROM{6, 0};
            constexpr TilePoint CITY_POS{7, 0};

            MobilityCostGrid openG(APC_W, APC_H);
            for (int y = 0; y < APC_H; ++y)
                for (int x = 0; x < APC_W; ++x)
                    openG.setTileCost(x, y, 1);

            {
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = APC_W;
                loc.height = APC_H;
                loc.grids = {openG};

                CombatPawn pApc = makePawn(ID_APC, APC_START, APC_MOVE, APC_COST, false);
                pApc.hasNativeWeapon = false;
                pApc.loadingPlace = 1;
                pApc.transportCapacity = true;
                pApc.compatiblePassengerKis = {1};

                CombatPawn pInf = makePawn(ID_INF, INF_START, CAP_MOVE, INF_COST, false);
                pInf.capper = true;
                loc.units = {pApc, pInf};
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [](int, int, int) -> double { return 0.0; };
                loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };

                KnownUnit kInf = makeKnownUnit(INF_START, 0, CAP_MOVE, 1, 1, true, true);
                kInf.canCapture = true;
                kInf.captureRate = UNIT_HP_STEPS;
                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(APC_W, APC_H, {
                    makeKnownUnit(APC_START, 0, APC_MOVE, 0, 0, false, false),
                    kInf,
                });

                PropertyFacts neutCity;
                neutCity.buildingIndex = 0;
                neutCity.x = CITY_POS.x;
                neutCity.y = CITY_POS.y;
                neutCity.buildingId = QStringLiteral("TOWN");
                neutCity.ownerId = NO_OWNER;
                neutCity.visible = true;
                neutCity.baseIncome = RAW_TOWN_INC;
                neutCity.incomePerTurn = RAW_TOWN_INC;
                neutCity.rawIncomePerTurn = RAW_TOWN_INC;
                neutCity.capturable = true;
                const std::vector<PropertyFacts> props{neutCity};

                CandidateBundle apcWait = makePosBundle(0, APC_START, APC_START, APC_COST, FULL_HP);
                CandidateBundle apcUnload = makePosBundle(0, APC_START, APC_DROP_FROM, APC_COST, FULL_HP);
                {
                    ServiceFacts sf;
                    sf.serviceKind = ServiceActionKind::Unload;
                    sf.cargoKnowledgeIndex = 1;
                    sf.partnerUnitId = 1;
                    sf.unloadTile = CITY_POS;
                    sf.cargoSlot = 0;
                    apcUnload.bundle.components.push_back(serviceComponent(sf));
                }
                CandidateBundle infWait = makePosBundle(1, INF_START, INF_START, INF_COST, FULL_HP);
                CandidateBundle infLoad = makePosBundle(1, INF_START, APC_START, INF_COST, FULL_HP);
                {
                    ServiceFacts sf;
                    sf.partnerUnitId = 0;
                    sf.serviceKind = ServiceActionKind::Load;
                    sf.transportSlotsAvailable = 1;
                    infLoad.bundle.components.push_back(serviceComponent(sf));
                }
                std::vector<CandidateBundle> apcCands{apcWait, apcUnload};
                std::vector<CandidateBundle> infCands{infWait, infLoad};
                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{ID_APC, APC_START}, {ID_INF, INF_START}};
                in.actors = {{0, ID_APC, apcCands}, {1, ID_INF, infCands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_APC, apcCands[0]));
                tp.claimDestination(a0, APC_START);
                const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_INF, infCands[0]));
                tp.claimDestination(a1, INF_START);
                const std::vector<MasterActorSelection> sel{
                    {ID_APC, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                    {ID_INF, a1, 0, MasterActorRole::Mutable, 0},
                };
                const auto ord = tp.executionOrder().order;
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = SESS_APC, .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                });
                expect(built.problem.has_value(), "v56_f(a): land APC problem builds");
                if (built.problem)
                {
                    const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                        .width = APC_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                        .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                        .rowX = INF_START.x, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                        .columns = {{CITY_POS.x, INF_COST, OwnerSign::Neutral}},
                    });
                    const ReplyBoard board{.width = APC_W, .height = APC_H, .combat = locPtr};
                    std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                    loc.workLeft = &work;
                    UnifiedTeamEvaluator eval(*built.problem, know, field, props, loc, board, 1, work, dummyHq, dummySlots);
                    const UnifiedTeamScore scWait = eval.evaluate(std::array<int, 2>{0, 0});
                    const UnifiedTeamScore scDrop = eval.evaluate(std::array<int, 2>{1, 1});
                    expect(scWait.valid && scDrop.valid &&
                               scDrop.postReplyStock > scWait.postReplyStock &&
                               scDrop.transportValue == 0 &&
                               scDrop.strictlyBetterThan(scWait),
                           "v56_f(a) (#303): land APC same-turn LOAD+drive+UNLOAD onto distant city beats wait via postReplyStock with zero transport double-count");
                }
            }

            {
                constexpr int HZ_W = 5;
                constexpr int HZ_H = 3;
                constexpr int CANNON_DMG_STEPS = 5;
                constexpr TilePoint TANK_ORIGIN{2, 1};
                constexpr TilePoint DODGE_SAFE{2, 0};
                constexpr TilePoint CANNON_POS{2, 2};
                constexpr TilePoint BEAM_LEFT_0{0, 1};
                constexpr TilePoint BEAM_LEFT_1{1, 1};
                constexpr TilePoint BEAM_RIGHT_1{3, 1};
                constexpr TilePoint BEAM_RIGHT_2{4, 1};

                MobilityCostGrid hzG(HZ_W, HZ_H);
                for (int y = 0; y < HZ_H; ++y)
                    for (int x = 0; x < HZ_W; ++x)
                        hzG.setTileCost(x, y, 1);

                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = HZ_W;
                loc.height = HZ_H;
                loc.grids = {hzG};
                loc.units = {makePawn(ID_TANK, TANK_ORIGIN, TANK_MOVE, TANK_COST, false)};
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [](int, int, int) -> double { return 0.0; };
                loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };
                BreakableTerrainTile cannon;
                cannon.tile = CANNON_POS;
                cannon.hpSteps = UNIT_HP_STEPS;
                cannon.hazardActiveE0 = true;
                cannon.hazardDamageSteps = CANNON_DMG_STEPS;
                cannon.hazardSingleTarget = true;
                cannon.hazardTiles = {TANK_ORIGIN, BEAM_LEFT_1, BEAM_RIGHT_1, BEAM_LEFT_0, BEAM_RIGHT_2};
                loc.breakableTerrains.push_back(cannon);

                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(HZ_W, HZ_H, {
                    makeKnownUnit(TANK_ORIGIN, 0, TANK_MOVE, 1, 1, true, true),
                });
                std::vector<CandidateBundle> tCands{
                    makePosBundle(0, TANK_ORIGIN, TANK_ORIGIN, TANK_COST, FULL_HP),
                    makePosBundle(0, TANK_ORIGIN, BEAM_LEFT_1, TANK_COST, FULL_HP),
                    makePosBundle(0, TANK_ORIGIN, BEAM_RIGHT_1, TANK_COST, FULL_HP),
                    makePosBundle(0, TANK_ORIGIN, DODGE_SAFE, TANK_COST, FULL_HP),
                };
                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{ID_TANK, TANK_ORIGIN}};
                in.actors = {{0, ID_TANK, tCands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_TANK, tCands[0]));
                tp.claimDestination(a0, TANK_ORIGIN);
                const std::vector<MasterActorSelection> sel{{ID_TANK, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
                const auto ord = tp.executionOrder().order;
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = SESS_HAZ, .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                });
                expect(built.problem.has_value(), "v56_f(b): Black Cannon hazard dodge problem builds");
                if (built.problem)
                {
                    const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                        .width = HZ_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                        .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                        .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                    });
                    const ReplyBoard board{.width = HZ_W, .height = HZ_H, .combat = locPtr};
                    std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                    loc.workLeft = &work;
                    const std::vector<int> start{0};
                    const std::vector<int> emptyFixed;
                    const auto res = optimizeUnifiedTeam(
                        *built.problem, know, field, {}, loc, board, start, emptyFixed, 1, work, dummyHq, dummySlots, allowAll);
                    const int chosen = res.bestTeam.empty() ? 0 : res.bestTeam.front();
                    expect(res.bestScore.valid && chosen == static_cast<int>(tCands.size()) - 1,
                           "v56_f(b) (#328): optimizeUnifiedTeam dodges active Black Cannon hazardTiles onto safe off-beam tile");
                }
            }
        }

        // v5.6 Commit 2: Multi-core UnifiedThreadPool + 1-thread vs 4-thread bit-identical zero-diff test.
        {
            constexpr int POOL_ITEMS = 64;
            constexpr int POOL_THREADS = 4;
            constexpr int INNER_ITEMS = 4;
            std::vector<int> poolOut(POOL_ITEMS, 0);
            UnifiedThreadPool::instance().parallelFor(POOL_ITEMS, POOL_THREADS, [&](int, int idx) {
                int nestedSum = 0;
                UnifiedThreadPool::instance().parallelFor(INNER_ITEMS, POOL_THREADS, [&](int, int sub) {
                    nestedSum += sub + 1;
                });
                poolOut[static_cast<std::size_t>(idx)] = idx * INNER_ITEMS + nestedSum;
            });
            bool poolOk = true;
            constexpr int INNER_SUM = INNER_ITEMS * (INNER_ITEMS + 1) / 2;
            for (int i = 0; i < POOL_ITEMS; ++i)
            {
                if (poolOut[static_cast<std::size_t>(i)] != i * INNER_ITEMS + INNER_SUM)
                    poolOk = false;
            }
            expect(poolOk, "v56_parallel_zero_diff(a): UnifiedThreadPool parallelFor executes all items and handles nested calls without deadlock");

            constexpr int PZ_W = 8;
            constexpr int PZ_H = 5;
            constexpr int SESS_PZ = 9567;
            constexpr int ID_INF_P = 56701;
            constexpr int ID_TANK1_P = 56702;
            constexpr int ID_TANK2_P = 56703;
            constexpr int ID_ARTY_P = 56704;
            constexpr int ID_EINF_P = 56705;
            constexpr int ID_ETANK_P = 56706;
            constexpr int TANK_MOVE_PZ = 6;
            constexpr int ARTY_MOVE_PZ = 5;
            constexpr int ARTY_MIN_R = 2;
            constexpr int ARTY_MAX_R = 4;
            constexpr int RAW_TOWN_INC_PZ = 1000;
            constexpr MilliFunds TANK_COST_PZ = 7'000'000;
            constexpr MilliFunds ARTY_COST_PZ = 6'000'000;
            constexpr double TANK_VS_TANK_DMG = 55.0;
            constexpr double TANK_VS_INF_DMG = 75.0;
            constexpr double ARTY_VS_INF_DMG = 90.0;
            constexpr double INF_VS_INF_DMG = 55.0;
            constexpr int TANK_VS_TANK_STEPS = 6;
            constexpr int TANK_VS_TANK_CTR = 3;
            constexpr int TANK_VS_INF_STEPS = 8;
            constexpr int ARTY_VS_INF_STEPS = 9;
            constexpr int MIN_EXPECTED_EVALS = 10;
            constexpr int KI_INF_P = 0;
            constexpr int KI_TANK1_P = 1;
            constexpr int KI_TANK2_P = 2;
            constexpr int KI_ARTY_P = 3;
            constexpr int KI_EINF_P = 4;
            constexpr int KI_ETANK_P = 5;

            constexpr TilePoint INF_ORIG{1, 0};
            constexpr TilePoint INF_STEP1{2, 0};
            constexpr TilePoint INF_STEP2{1, 1};
            constexpr TilePoint TOWN_TILE{3, 0};
            constexpr TilePoint T1_ORIG{2, 2};
            constexpr TilePoint T1_UP{2, 1};
            constexpr TilePoint T1_DOWN{2, 3};
            constexpr TilePoint T2_ORIG{3, 2};
            constexpr TilePoint T2_DOWN{3, 3};
            constexpr TilePoint T2_ADV{4, 3};
            constexpr TilePoint FIRE_TILE_TANK{4, 2};
            constexpr TilePoint FIRE_TILE_INF{3, 1};
            constexpr TilePoint ARTY_ORIG{1, 2};
            constexpr TilePoint ARTY_UP{1, 1};
            constexpr TilePoint ARTY_DOWN{1, 3};
            constexpr TilePoint EINF_ORIG{4, 1};
            constexpr TilePoint ETANK_ORIG{5, 2};

            MobilityCostGrid pzGrid(PZ_W, PZ_H);
            for (int y = 0; y < PZ_H; ++y)
            {
                for (int x = 0; x < PZ_W; ++x)
                    pzGrid.setTileCost(x, y, 1);
            }

            const auto makeCombatEnv = [&]() {
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = PZ_W;
                loc.height = PZ_H;
                loc.grids = {pzGrid};

                CombatPawn pInf = makePawn(ID_INF_P, INF_ORIG, CAP_MOVE, INF_COST, false);
                pInf.capper = true;
                CombatPawn pT1 = makePawn(ID_TANK1_P, T1_ORIG, TANK_MOVE_PZ, TANK_COST_PZ, false);
                CombatPawn pT2 = makePawn(ID_TANK2_P, T2_ORIG, TANK_MOVE_PZ, TANK_COST_PZ, false);
                CombatPawn pArty = makePawn(ID_ARTY_P, ARTY_ORIG, ARTY_MOVE_PZ, ARTY_COST_PZ, false);
                CombatPawn pEInf = makePawn(ID_EINF_P, EINF_ORIG, CAP_MOVE, INF_COST, true);
                pEInf.capper = true;
                CombatPawn pETank = makePawn(ID_ETANK_P, ETANK_ORIG, TANK_MOVE_PZ, TANK_COST_PZ, true);
                loc.units = {pInf, pT1, pT2, pArty, pEInf, pETank};

                loc.weapon = [](int a, int b, int) -> double {
                    if ((a == KI_TANK1_P || a == KI_TANK2_P) && b == KI_ETANK_P) return TANK_VS_TANK_DMG;
                    if ((a == KI_TANK1_P || a == KI_TANK2_P) && b == KI_EINF_P) return TANK_VS_INF_DMG;
                    if (a == KI_ARTY_P && b == KI_EINF_P) return ARTY_VS_INF_DMG;
                    if (a == KI_ETANK_P && (b == KI_TANK1_P || b == KI_TANK2_P || b == KI_ARTY_P)) return TANK_VS_TANK_DMG;
                    if (a == KI_ETANK_P && b == KI_INF_P) return TANK_VS_INF_DMG;
                    if (a == KI_EINF_P && b == KI_INF_P) return INF_VS_INF_DMG;
                    return 0.0;
                };
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.ownFire = [](int a, TilePoint, int b, double aHp, double tHp, std::array<int, 2>) {
                    OwnFireReport rep{};
                    double base = 0.0;
                    if ((a == KI_TANK1_P || a == KI_TANK2_P) && b == KI_ETANK_P) base = TANK_VS_TANK_DMG;
                    else if ((a == KI_TANK1_P || a == KI_TANK2_P) && b == KI_EINF_P) base = TANK_VS_INF_DMG;
                    else if (a == KI_ARTY_P && b == KI_EINF_P) base = ARTY_VS_INF_DMG;
                    if (base > 0.0)
                    {
                        rep.damage = base * aHp / FULL_HP;
                        rep.weapon = 0;
                        if (a != KI_ARTY_P && b == KI_ETANK_P && tHp > rep.damage / FULL_HP)
                        {
                            rep.counter = TANK_VS_TANK_DMG * (tHp - rep.damage / FULL_HP) / FULL_HP;
                            rep.counterWeapon = 0;
                        }
                    }
                    return rep;
                };
                return locPtr;
            };

            KnownUnit kInf = makeKnownUnit(INF_ORIG, 0, CAP_MOVE, 1, 1, true, true);
            kInf.canCapture = true;
            kInf.captureRate = UNIT_HP_STEPS;
            KnownUnit kT1 = makeKnownUnit(T1_ORIG, 0, TANK_MOVE_PZ, 1, 1, true, true);
            KnownUnit kT2 = makeKnownUnit(T2_ORIG, 0, TANK_MOVE_PZ, 1, 1, true, true);
            KnownUnit kArty = makeKnownUnit(ARTY_ORIG, 0, ARTY_MOVE_PZ, ARTY_MIN_R, ARTY_MAX_R, false, true);
            KnownUnit kEInf = makeKnownUnit(EINF_ORIG, 1, CAP_MOVE, 1, 1, true, true);
            kEInf.canCapture = true;
            kEInf.captureRate = UNIT_HP_STEPS;
            KnownUnit kETank = makeKnownUnit(ETANK_ORIG, 1, TANK_MOVE_PZ, 1, 1, true, true);
            const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(
                PZ_W, PZ_H, {kInf, kT1, kT2, kArty, kEInf, kETank});

            PropertyFacts neutTown;
            neutTown.buildingIndex = 0;
            neutTown.x = TOWN_TILE.x;
            neutTown.y = TOWN_TILE.y;
            neutTown.buildingId = QStringLiteral("TOWN");
            neutTown.ownerId = NO_OWNER;
            neutTown.visible = true;
            neutTown.baseIncome = RAW_TOWN_INC_PZ;
            neutTown.incomePerTurn = RAW_TOWN_INC_PZ;
            neutTown.rawIncomePerTurn = RAW_TOWN_INC_PZ;
            neutTown.capturable = true;
            const std::vector<PropertyFacts> props{neutTown};

            const auto makeFireCand = [&](int ki, TilePoint orig, TilePoint dst, MilliFunds cost,
                                          int targetId, TilePoint targetTile, MilliFunds targetCost,
                                          int dmgSteps, int ctrSteps, double dmgRaw, double ctrRaw) {
                CandidateBundle cb = makePosBundle(ki, orig, dst, cost, FULL_HP);
                FireFacts ff;
                ff.targetUnitId = targetId;
                ff.targetTile = targetTile;
                ff.targetReplacementCost = targetCost;
                ff.targetHpSteps = UNIT_HP_STEPS;
                ff.targetRealHp = FULL_HP;
                ff.damageSteps = dmgSteps;
                ff.counterSteps = ctrSteps;
                ff.isolated = OwnFireReport{
                    .damage = dmgRaw, .counter = ctrRaw, .weapon = 0,
                    .counterWeapon = ctrSteps > 0 ? 0 : -1,
                };
                cb.bundle.components.push_back(fireComponent(ff));
                return cb;
            };

            CandidateBundle infCap = makePosBundle(KI_INF_P, INF_ORIG, TOWN_TILE, INF_COST, FULL_HP);
            {
                constexpr MilliFunds MILLI_PER_FUND_PZ = 1000;
                CaptureFacts cf;
                cf.income = {RAW_TOWN_INC_PZ * MILLI_PER_FUND_PZ, 0};
                cf.ownerBefore = OwnerSign::Neutral;
                cf.ownerAfter = OwnerSign::Ours;
                cf.turnsUntilOwned = 1;
                infCap.bundle.components.push_back(captureComponent(cf));
            }
            std::vector<CandidateBundle> infCands{
                makePosBundle(KI_INF_P, INF_ORIG, INF_ORIG, INF_COST, FULL_HP),
                makePosBundle(KI_INF_P, INF_ORIG, INF_STEP1, INF_COST, FULL_HP),
                makePosBundle(KI_INF_P, INF_ORIG, INF_STEP2, INF_COST, FULL_HP),
                makePosBundle(KI_INF_P, INF_ORIG, TOWN_TILE, INF_COST, FULL_HP),
                infCap,
            };
            std::vector<CandidateBundle> t1Cands{
                makePosBundle(KI_TANK1_P, T1_ORIG, T1_ORIG, TANK_COST_PZ, FULL_HP),
                makePosBundle(KI_TANK1_P, T1_ORIG, T1_UP, TANK_COST_PZ, FULL_HP),
                makePosBundle(KI_TANK1_P, T1_ORIG, T1_DOWN, TANK_COST_PZ, FULL_HP),
                makePosBundle(KI_TANK1_P, T1_ORIG, T2_ORIG, TANK_COST_PZ, FULL_HP),
                makePosBundle(KI_TANK1_P, T1_ORIG, FIRE_TILE_TANK, TANK_COST_PZ, FULL_HP),
                makeFireCand(KI_TANK1_P, T1_ORIG, FIRE_TILE_TANK, TANK_COST_PZ, KI_ETANK_P, ETANK_ORIG,
                             TANK_COST_PZ, TANK_VS_TANK_STEPS, TANK_VS_TANK_CTR, TANK_VS_TANK_DMG, TANK_VS_TANK_DMG / 2.0),
                makeFireCand(KI_TANK1_P, T1_ORIG, FIRE_TILE_INF, TANK_COST_PZ, KI_EINF_P, EINF_ORIG,
                             INF_COST, TANK_VS_INF_STEPS, 0, TANK_VS_INF_DMG, 0.0),
            };
            std::vector<CandidateBundle> t2Cands{
                makePosBundle(KI_TANK2_P, T2_ORIG, T2_ORIG, TANK_COST_PZ, FULL_HP),
                makePosBundle(KI_TANK2_P, T2_ORIG, T2_DOWN, TANK_COST_PZ, FULL_HP),
                makePosBundle(KI_TANK2_P, T2_ORIG, T2_ADV, TANK_COST_PZ, FULL_HP),
                makePosBundle(KI_TANK2_P, T2_ORIG, FIRE_TILE_TANK, TANK_COST_PZ, FULL_HP),
                makeFireCand(KI_TANK2_P, T2_ORIG, FIRE_TILE_TANK, TANK_COST_PZ, KI_ETANK_P, ETANK_ORIG,
                             TANK_COST_PZ, TANK_VS_TANK_STEPS, TANK_VS_TANK_CTR, TANK_VS_TANK_DMG, TANK_VS_TANK_DMG / 2.0),
                makeFireCand(KI_TANK2_P, T2_ORIG, FIRE_TILE_INF, TANK_COST_PZ, KI_EINF_P, EINF_ORIG,
                             INF_COST, TANK_VS_INF_STEPS, 0, TANK_VS_INF_DMG, 0.0),
            };
            std::vector<CandidateBundle> artyCands{
                makePosBundle(KI_ARTY_P, ARTY_ORIG, ARTY_ORIG, ARTY_COST_PZ, FULL_HP),
                makePosBundle(KI_ARTY_P, ARTY_ORIG, ARTY_UP, ARTY_COST_PZ, FULL_HP),
                makePosBundle(KI_ARTY_P, ARTY_ORIG, ARTY_DOWN, ARTY_COST_PZ, FULL_HP),
                makePosBundle(KI_ARTY_P, ARTY_ORIG, T1_ORIG, ARTY_COST_PZ, FULL_HP),
                makeFireCand(KI_ARTY_P, ARTY_ORIG, ARTY_ORIG, ARTY_COST_PZ, KI_EINF_P, EINF_ORIG,
                             INF_COST, ARTY_VS_INF_STEPS, 0, ARTY_VS_INF_DMG, 0.0),
            };

            AssignmentInput in;
            in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            in.unitLinks = {
                {ID_INF_P, INF_ORIG}, {ID_TANK1_P, T1_ORIG}, {ID_TANK2_P, T2_ORIG},
                {ID_ARTY_P, ARTY_ORIG}, {ID_EINF_P, EINF_ORIG}, {ID_ETANK_P, ETANK_ORIG},
            };
            in.actors = {
                {KI_INF_P, ID_INF_P, infCands},
                {KI_TANK1_P, ID_TANK1_P, t1Cands},
                {KI_TANK2_P, ID_TANK2_P, t2Cands},
                {KI_ARTY_P, ID_ARTY_P, artyCands},
            };
            TurnPlan tp;
            const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_INF_P, infCands[0]));
            tp.claimDestination(a0, INF_ORIG);
            const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_TANK1_P, t1Cands[0]));
            tp.claimDestination(a1, T1_ORIG);
            const auto a2 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_TANK2_P, t2Cands[0]));
            tp.claimDestination(a2, T2_ORIG);
            const auto a3 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_ARTY_P, artyCands[0]));
            tp.claimDestination(a3, ARTY_ORIG);
            const std::vector<MasterActorSelection> sel{
                {ID_INF_P, a0, 0, MasterActorRole::Mutable, 0},
                {ID_TANK1_P, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {ID_TANK2_P, a2, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {ID_ARTY_P, a3, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
            };
            const auto ord = tp.executionOrder().order;
            const auto built = buildMasterAssignmentProblem(in, {
                .sessionIdentity = SESS_PZ, .selections = sel,
                .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
            });
            expect(built.problem.has_value(), "v56_parallel_zero_diff(b): multi-actor problem builds");
            if (built.problem)
            {
                const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = PZ_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                    .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                    .rowX = INF_ORIG.x, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                    .columns = {{TOWN_TILE.x, INF_COST, OwnerSign::Neutral}},
                });
                const std::vector<int> start{0, 0, 0, 0};
                const std::vector<int> emptyFixed;

                auto loc1 = makeCombatEnv();
                const ReplyBoard board1{.width = PZ_W, .height = PZ_H, .combat = loc1};
                std::int64_t work1 = UNIFIED_SEARCH_WORK_BUDGET;
                loc1->workLeft = &work1;
                UnifiedTeamSearchResult res1;
                {
                    ScopedUnifiedThreadOverride singleThread(1);
                    res1 = optimizeUnifiedTeam(
                        *built.problem, know, field, props, *loc1, board1, start, emptyFixed,
                        1, work1, dummyHq, dummySlots, allowAll);
                }

                auto loc4 = makeCombatEnv();
                const ReplyBoard board4{.width = PZ_W, .height = PZ_H, .combat = loc4};
                std::int64_t work4 = UNIFIED_SEARCH_WORK_BUDGET;
                loc4->workLeft = &work4;
                UnifiedTeamSearchResult res4;
                {
                    ScopedUnifiedThreadOverride fourThreads(POOL_THREADS);
                    res4 = optimizeUnifiedTeam(
                        *built.problem, know, field, props, *loc4, board4, start, emptyFixed,
                        1, work4, dummyHq, dummySlots, allowAll);
                }

                const bool scoresIdentical =
                    res1.bestScore.valid && res4.bestScore.valid &&
                    res1.bestScore.worstHqRank == res4.bestScore.worstHqRank &&
                    res1.bestScore.worstEconomicValue == res4.bestScore.worstEconomicValue &&
                    res1.bestScore.abandonedCapturePoints == res4.bestScore.abandonedCapturePoints &&
                    res1.bestScore.geodesicProgress == res4.bestScore.geodesicProgress &&
                    res1.bestScore.realizedMaterial == res4.bestScore.realizedMaterial &&
                    res1.bestScore.postReplyStock == res4.bestScore.postReplyStock &&
                    res1.bestScore.forwardCoverage == res4.bestScore.forwardCoverage &&
                    res1.bestScore.factoryValue == res4.bestScore.factoryValue &&
                    res1.bestScore.transportValue == res4.bestScore.transportValue;
                const bool searchIdentical =
                    res1.bestTeam == res4.bestTeam &&
                    res1.bestFireOrders == res4.bestFireOrders &&
                    res1.evals == res4.evals &&
                    res1.evals >= MIN_EXPECTED_EVALS &&
                    res1.pruned == res4.pruned &&
                    res1.sweeps == res4.sweeps &&
                    res1.pairImprovements == res4.pairImprovements &&
                    res1.winningSeed == res4.winningSeed &&
                    work1 == work4;
                expect(scoresIdentical && searchIdentical,
                       "v56_parallel_zero_diff(c): 1-thread vs 4-thread optimizeUnifiedTeam produces bit-identical team, fireOrders, score, evals, pruned, sweeps, pairImprovements, winningSeed, and remaining work");
            }
        }
    }
}
