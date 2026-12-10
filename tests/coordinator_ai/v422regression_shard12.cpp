#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O0,no-var-tracking,no-var-tracking-assignments")
#endif
#include "tests/coordinator_ai/v422regression_common.h"

namespace V422RegressionTests
{
    void runShard12(ExpectFn expect)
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

            // v59_7: Multi-passenger simultaneous ACTION_UNLOAD (ARTILLERY + RECON screened co-drop beats solo unscreened ARTILLERY drop).
            {
                constexpr int V597_W = 15;
                constexpr int V597_H = 4;
                constexpr int V597_SESS = 9597;
                constexpr int V597_ID_TR = 59701;
                constexpr int V597_ID_ARTY = 59702;
                constexpr int V597_ID_RECON = 59703;
                constexpr int V597_ID_EN = 59704;
                constexpr int V597_TR_MOVE = 6;
                constexpr int V597_ARTY_MOVE = 5;
                constexpr int V597_ARTY_MIN_R = 2;
                constexpr int V597_ARTY_MAX_R = 3;
                constexpr int V597_RECON_MOVE = 8;
                constexpr int V597_SEA_MAX_X = 4;
                constexpr MilliFunds V597_LANDER_COST = 12'000'000;
                constexpr MilliFunds V597_ARTY_COST = 6'000'000;
                constexpr MilliFunds V597_RECON_COST = 4'000'000;
                constexpr double V597_TANK_VS_ARTY = 70.0;
                constexpr double V597_TANK_VS_RECON = 85.0;
                constexpr double V597_ARTY_VS_TANK = 70.0;
                constexpr double V597_RECON_VS_TANK = 6.0;
                constexpr TilePoint V597_TR_START{3, 1};
                constexpr TilePoint V597_SHOAL{4, 1};
                constexpr TilePoint V597_DROP_ARTY{5, 1};
                constexpr TilePoint V597_DROP_RECON{4, 2};
                constexpr TilePoint V597_EN_POS{13, 1};

                MobilityCostGrid landG(V597_W, V597_H);
                MobilityCostGrid seaG(V597_W, V597_H);
                for (int y = 0; y < V597_H; ++y)
                {
                    for (int x = 0; x < V597_W; ++x)
                    {
                        const bool isSea = x < V597_SEA_MAX_X;
                        const bool isShoal = (x == V597_SEA_MAX_X && y == 1);
                        landG.setTileCost(x, y, isSea ? IMPASSABLE_COST : 1);
                        seaG.setTileCost(x, y, (isSea || isShoal) ? 1 : IMPASSABLE_COST);
                    }
                }
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = V597_W;
                loc.height = V597_H;
                loc.grids = {landG, seaG};
                CombatPawn tr = makePawn(V597_ID_TR, V597_TR_START, V597_TR_MOVE, V597_LANDER_COST, false);
                tr.grid = 1;
                tr.travelGrid = 1;
                tr.transportCapacity = true;
                tr.loadingPlace = 2;
                tr.loadedUnitCount = 2;
                tr.loadedCargoKis = {1, 2};
                tr.hasNativeWeapon = false;
                CombatPawn arty = makePawn(V597_ID_ARTY, INVALID_TILE, V597_ARTY_MOVE, V597_ARTY_COST, false);
                arty.present = false;
                arty.carrierKnowledgeIndex = 0;
                CombatPawn recon = makePawn(V597_ID_RECON, INVALID_TILE, V597_RECON_MOVE, V597_RECON_COST, false);
                recon.present = false;
                recon.carrierKnowledgeIndex = 0;
                CombatPawn en = makePawn(V597_ID_EN, V597_EN_POS, TANK_MOVE, TANK_COST, true);
                loc.units = {tr, arty, recon, en};
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [](int atk, int def, int dist) -> double {
                    if (atk == 1 && def == 3 && dist >= V597_ARTY_MIN_R && dist <= V597_ARTY_MAX_R)
                        return V597_ARTY_VS_TANK;
                    if (atk == 2 && def == 3 && dist == 1) return V597_RECON_VS_TANK;
                    if (atk == 3 && def == 1 && dist == 1) return V597_TANK_VS_ARTY;
                    if (atk == 3 && def == 2 && dist == 1) return V597_TANK_VS_RECON;
                    return 0.0;
                };
                KnownUnit kArty597 = makeKnownUnit(V597_TR_START, 0, V597_ARTY_MOVE, V597_ARTY_MIN_R, V597_ARTY_MAX_R, true, false);
                kArty597.carrier = 0;
                KnownUnit kRecon597 = makeKnownUnit(V597_TR_START, 0, V597_RECON_MOVE, 1, 1, true, true);
                kRecon597.carrier = 0;
                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(V597_W, V597_H, {
                    makeKnownUnit(V597_TR_START, 0, V597_TR_MOVE, 0, 0, false, false),
                    kArty597,
                    kRecon597,
                    makeKnownUnit(V597_EN_POS, 1, TANK_MOVE, 1, 1, true, true),
                });

                CandidateBundle trWait = makePosBundle(0, V597_TR_START, V597_TR_START, V597_LANDER_COST, FULL_HP);
                CandidateBundle trSoloArty = makePosBundle(0, V597_TR_START, V597_SHOAL, V597_LANDER_COST, FULL_HP);
                {
                    ServiceFacts sf;
                    sf.serviceKind = ServiceActionKind::Unload;
                    sf.cargoSlot = 0;
                    sf.cargoKnowledgeIndex = 1;
                    sf.unloadTile = V597_DROP_ARTY;
                    trSoloArty.bundle.components.push_back(serviceComponent(sf));
                }
                CandidateBundle trDualDrop = makePosBundle(0, V597_TR_START, V597_SHOAL, V597_LANDER_COST, FULL_HP);
                {
                    ServiceFacts sfA;
                    sfA.serviceKind = ServiceActionKind::Unload;
                    sfA.cargoSlot = 0;
                    sfA.cargoKnowledgeIndex = 1;
                    sfA.unloadTile = V597_DROP_ARTY;
                    ServiceFacts sfR;
                    sfR.serviceKind = ServiceActionKind::Unload;
                    sfR.cargoSlot = 1;
                    sfR.cargoKnowledgeIndex = 2;
                    sfR.unloadTile = V597_DROP_RECON;
                    trDualDrop.bundle.components.push_back(serviceComponent(sfA));
                    trDualDrop.bundle.components.push_back(serviceComponent(sfR));
                }
                std::vector<CandidateBundle> trCands{trWait, trSoloArty, trDualDrop};
                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{V597_ID_TR, V597_TR_START}, {NO_UNIT, INVALID_TILE}, {NO_UNIT, INVALID_TILE}, {V597_ID_EN, V597_EN_POS}};
                in.actors = {{0, V597_ID_TR, trCands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, V597_ID_TR, trCands[0]));
                tp.claimDestination(a0, V597_TR_START);
                const std::vector<MasterActorSelection> sel{{V597_ID_TR, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = V597_SESS, .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = tp.executionOrder().order,
                });
                const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = V597_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                    .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = V597_TR_MOVE,
                    .rowX = 0, .carried = 0, .columns = {},
                });
                const ReplyBoard board{.width = V597_W, .height = V597_H, .combat = locPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                loc.workLeft = &work;
                const std::vector<PropertyFacts> noProps;
                UnifiedTeamEvaluator evaluator(*built.problem, know, field, noProps, loc, board, 1, work, dummyHq, dummySlots);
                ReplyPassEvaluation evalSolo;
                ReplyPassEvaluation evalDual;
                const std::vector<int> chSolo{1};
                const std::vector<int> chDual{2};
                const auto scSolo = evaluator.evaluate(chSolo, nullptr, &evalSolo, {}, false);
                const auto scDual = evaluator.evaluate(chDual, nullptr, &evalDual, {}, false);
                expect(scDual.valid && scSolo.valid && scDual.worstEconomicValue > scSolo.worstEconomicValue,
                       "v59_7: simultaneous ARTILLERY + RECON multi-unload strictly outscores solo unscreened ARTILLERY drop");
            }

            // v59_8: Port builds counter-SUBMARINE vs live enemy BATTLESHIP using authentic CoW/AWDS weapon tables despite open enemy Port.
            {
                constexpr int V598_W = 14;
                constexpr int V598_H = 3;
                constexpr int V598_ROW = 1;
                constexpr int V598_HORIZON = 10;
                constexpr int V598_SUB_MOVE = 5;
                constexpr int V598_CRU_MOVE = 6;
                constexpr int V598_BS_MOVE = 5;
                constexpr int V598_BS_MIN_R = 2;
                constexpr int V598_BS_MAX_R = 6;
                constexpr int V598_UNIT_TYPE_NAVAL = 16;
                constexpr MilliFunds V598_SUB_COST = 20'000'000;
                constexpr MilliFunds V598_CRU_COST = 18'000'000;
                constexpr MilliFunds V598_BS_COST = 28'000'000;
                constexpr MilliFunds V598_FUNDS = 20'000'000;
                constexpr MilliFunds V598_INCOME = 18'000'000;
                constexpr MilliFunds V598_BS_THREAT = 6'000'000;
                constexpr double V598_SUB_VS_BS = 65.0;
                constexpr double V598_SUB_VS_CRU = 25.0;
                constexpr double V598_SUB_VS_SUB = 55.0;
                constexpr double V598_CRU_VS_SUB = 90.0;
                constexpr double V598_CRU_VS_BS = 5.0;
                constexpr double V598_CRU_VS_CRU = 25.0;
                constexpr double V598_BS_VS_BS = 50.0;
                constexpr double V598_BS_VS_CRU = 95.0;
                constexpr int V598_EN_BS_X = 7;
                constexpr int V598_EN_PORT_X = 12;

                MobilityCostGrid seaG(V598_W, V598_H);
                for (int y = 0; y < V598_H; ++y)
                    for (int x = 0; x < V598_W; ++x)
                        seaG.setTileCost(x, y, 1);

                ProductionModelInput inp;
                inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                inp.width = V598_W;
                inp.height = V598_H;
                inp.horizonTurns = V598_HORIZON;
                inp.currentFunds = V598_FUNDS;
                inp.nextTurnIncome = V598_INCOME;
                inp.grids = {seaG};

                ProductionUnitTemplate subT;
                subT.unitId = QStringLiteral("SUBMARINE");
                subT.cost = V598_SUB_COST;
                subT.movementPoints = V598_SUB_MOVE;
                subT.hasWeapons = true;
                subT.isStealthCapable = true;
                subT.unitType = V598_UNIT_TYPE_NAVAL;
                subT.gridId = 0;
                subT.baseDamageVsEnemy = {V598_SUB_VS_BS};
                subT.returnDamageFromEnemy = {0.0};
                subT.enemyCanAttackStealthedMe = {0};
                subT.baseDamageVsTemplate = {V598_SUB_VS_SUB, V598_SUB_VS_CRU, V598_SUB_VS_BS};
                subT.canAttackStealthedTemplate = {1, 0, 0};

                ProductionUnitTemplate cruT;
                cruT.unitId = QStringLiteral("CRUISER");
                cruT.cost = V598_CRU_COST;
                cruT.movementPoints = V598_CRU_MOVE;
                cruT.hasWeapons = true;
                cruT.unitType = V598_UNIT_TYPE_NAVAL;
                cruT.gridId = 0;
                cruT.baseDamageVsEnemy = {V598_CRU_VS_BS};
                cruT.returnDamageFromEnemy = {0.0};
                cruT.baseDamageVsTemplate = {V598_CRU_VS_SUB, V598_CRU_VS_CRU, V598_CRU_VS_BS};
                cruT.canAttackStealthedTemplate = {1, 1, 1};

                ProductionUnitTemplate bsT;
                bsT.unitId = QStringLiteral("BATTLESHIP");
                bsT.cost = V598_BS_COST;
                bsT.movementPoints = V598_BS_MOVE;
                bsT.minRange = V598_BS_MIN_R;
                bsT.maxRange = V598_BS_MAX_R;
                bsT.canMoveAndFire = false;
                bsT.hasWeapons = true;
                bsT.unitType = V598_UNIT_TYPE_NAVAL;
                bsT.gridId = 0;
                bsT.baseDamageVsEnemy = {V598_BS_VS_BS};
                bsT.returnDamageFromEnemy = {0.0};
                bsT.baseDamageVsTemplate = {0.0, V598_BS_VS_CRU, V598_BS_VS_BS};
                bsT.canAttackStealthedTemplate = {0, 1, 1};

                inp.templates = {subT, cruT, bsT};
                inp.sites.push_back(UnifiedProductionSite{
                    .tile = {1, V598_ROW}, .owner = OwnerSign::Ours,
                    .buildingId = QStringLiteral("HARBOUR"), .buildableTemplateIndices = {0, 1, 2}});
                inp.sites.push_back(UnifiedProductionSite{
                    .tile = {V598_EN_PORT_X, V598_ROW}, .owner = OwnerSign::Enemy,
                    .buildingId = QStringLiteral("HARBOUR"), .buildableTemplateIndices = {0, 1, 2},
                    .ownerAvailableFunds = V598_CRU_COST});
                inp.enemies.push_back(ProductionEnemyUnit{
                    .tile = {V598_EN_BS_X, V598_ROW}, .gridId = 0, .replacementCost = V598_BS_COST,
                    .hp = UNIFIED_PROD_FULL_HP, .movementPoints = V598_BS_MOVE,
                    .minRange = V598_BS_MIN_R, .maxRange = V598_BS_MAX_R, .canMoveAndFire = false,
                    .perTurnThreat = V598_BS_THREAT, .unitType = V598_UNIT_TYPE_NAVAL});

                UnifiedProductionModel model(inp);
                const std::array<TilePoint, 1> openPort{TilePoint{1, V598_ROW}};
                const ProductionPlan plan = model.planBuilds(openPort, V598_FUNDS);
                expect(!plan.orders.empty() && plan.orders.front().unitId == QStringLiteral("SUBMARINE") &&
                           plan.orders.front().combatGain > 0,
                       "v59_8: Port builds counter-SUBMARINE vs live enemy BATTLESHIP using authentic CoW/AWDS damage tables");
            }

            // v59_9: Indirects hard-guarded (0.0 damage) vs stealthed units + empty CRUISER on 0-heli map gets 0 phantom ferry staging.
            {
                constexpr int V599_W = 10;
                constexpr int V599_H = 1;
                constexpr int V599_SESS = 9599;
                constexpr int V599_ID_BS = 59901;
                constexpr int V599_ID_CRU = 59902;
                constexpr int V599_ID_SUB = 59903;
                constexpr int V599_BS_MIN_R = 2;
                constexpr int V599_BS_MAX_R = 6;
                constexpr int V599_SHIP_MOVE = 5;
                constexpr MilliFunds V599_BS_COST = 28'000'000;
                constexpr MilliFunds V599_CRU_COST = 18'000'000;
                constexpr MilliFunds V599_SUB_COST = 20'000'000;
                constexpr double V599_RAW_DMG = 90.0;
                constexpr TilePoint V599_BS_POS{1, 0};
                constexpr TilePoint V599_CRU_POS{2, 0};
                constexpr TilePoint V599_SUB_POS{4, 0};

                MobilityCostGrid seaG(V599_W, V599_H);
                for (int x = 0; x < V599_W; ++x)
                    seaG.setTileCost(x, 0, 1);
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = V599_W;
                loc.height = V599_H;
                loc.grids = {seaG};
                CombatPawn bs = makePawn(V599_ID_BS, V599_BS_POS, V599_SHIP_MOVE, V599_BS_COST, false);
                CombatPawn cru = makePawn(V599_ID_CRU, V599_CRU_POS, V599_SHIP_MOVE, V599_CRU_COST, false);
                cru.transportCapacity = true;
                cru.loadingPlace = 2;
                cru.loadedUnitCount = 0;
                cru.hasNativeWeapon = true;
                CombatPawn sub = makePawn(V599_ID_SUB, V599_SUB_POS, V599_SHIP_MOVE, V599_SUB_COST, true);
                sub.isStealthed = true;
                loc.units = {bs, cru, sub};
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [](int atk, int def, int dist) -> double {
                    if (atk == 0 && def == 2 && dist >= V599_BS_MIN_R && dist <= V599_BS_MAX_R)
                        return V599_RAW_DMG;
                    return 0.0;
                };
                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(V599_W, V599_H, {
                    makeKnownUnit(V599_BS_POS, 0, V599_SHIP_MOVE, V599_BS_MIN_R, V599_BS_MAX_R, true, false),
                    makeKnownUnit(V599_CRU_POS, 0, V599_SHIP_MOVE, 1, 1, true, true),
                    makeKnownUnit(V599_SUB_POS, 1, V599_SHIP_MOVE, 1, 1, true, true),
                });
                std::vector<CandidateBundle> bsCands{makePosBundle(0, V599_BS_POS, V599_BS_POS, V599_BS_COST, FULL_HP)};
                std::vector<CandidateBundle> cruCands{makePosBundle(1, V599_CRU_POS, V599_CRU_POS, V599_CRU_COST, FULL_HP)};
                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{V599_ID_BS, V599_BS_POS}, {V599_ID_CRU, V599_CRU_POS}, {V599_ID_SUB, V599_SUB_POS}};
                in.actors = {{0, V599_ID_BS, bsCands}, {1, V599_ID_CRU, cruCands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, V599_ID_BS, bsCands[0]));
                tp.claimDestination(a0, V599_BS_POS);
                const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, V599_ID_CRU, cruCands[0]));
                tp.claimDestination(a1, V599_CRU_POS);
                const std::vector<MasterActorSelection> sel{
                    {V599_ID_BS, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                    {V599_ID_CRU, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                };
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = V599_SESS, .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = tp.executionOrder().order,
                });
                const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = V599_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                    .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = V599_SHIP_MOVE,
                    .rowX = 0, .carried = 0, .columns = {},
                });
                const ReplyBoard board{.width = V599_W, .height = V599_H, .combat = locPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                loc.workLeft = &work;
                const std::vector<PropertyFacts> noProps;
                UnifiedTeamEvaluator evaluator(*built.problem, know, field, noProps, loc, board, 1, work, dummyHq, dummySlots);
                ReplyPassEvaluation econEval;
                const std::vector<int> choices{0, 0};
                (void)evaluator.evaluate(choices, nullptr, &econEval, {}, false);
                expect(evaluator.testForwardBoardCoverageValue(econEval) == 0 &&
                           evaluator.testTransportContinuationValue(econEval) == 0,
                       "v59_9: indirect Battleship deals 0 forward coverage to stealthed Sub and empty Cruiser gets 0 phantom ferry value");
            }

            // v59_10: Ai test 2 (20x20 0-factory 0-income HQ): Day 1 simultaneous 2-Infantry unload + Day 2 zero Load/Unload ping-pong.
            {
                constexpr int V5910_W = 20;
                constexpr int V5910_H = 20;
                constexpr int V5910_SESS1 = 95910;
                constexpr int V5910_SESS2 = 95911;
                constexpr int V5910_ID_INF1 = 59101;
                constexpr int V5910_ID_INF2 = 59102;
                constexpr int V5910_ID_BOAT = 59103;
                constexpr int V5910_ID_EN = 59104;
                constexpr int V5910_INF_MOVE = 3;
                constexpr int V5910_BOAT_MOVE = 7;
                constexpr int V5910_SEA_MIN_X = 6;
                constexpr int V5910_SEA_MAX_X = 10;
                constexpr MilliFunds V5910_BOAT_COST = 7'500'000;
                constexpr MilliFunds V5910_EN_CAP = 93'000'000;
                constexpr TilePoint V5910_INF1_D1{5, 4};
                constexpr TilePoint V5910_INF2_D1{5, 6};
                constexpr TilePoint V5910_BOAT_D1{6, 5};
                constexpr TilePoint V5910_SHOAL{10, 5};
                constexpr TilePoint V5910_DROP1{11, 5};
                constexpr TilePoint V5910_DROP2{10, 4};
                constexpr TilePoint V5910_ECITY1{11, 4};
                constexpr TilePoint V5910_ECITY2{11, 6};
                constexpr TilePoint V5910_EHQ{16, 5};
                constexpr TilePoint V5910_EN_POS{16, 18};

                MobilityCostGrid landG(V5910_W, V5910_H);
                MobilityCostGrid seaG(V5910_W, V5910_H);
                for (int y = 0; y < V5910_H; ++y)
                {
                    for (int x = 0; x < V5910_W; ++x)
                    {
                        const bool isSea = (x >= V5910_SEA_MIN_X && x <= V5910_SEA_MAX_X);
                        const bool isCoast = (x == V5910_SEA_MIN_X && y == 5) ||
                                             (x == V5910_SEA_MAX_X && (y == 4 || y == 5 || y == 6));
                        landG.setTileCost(x, y, (isSea && !isCoast) ? IMPASSABLE_COST : 1);
                        seaG.setTileCost(x, y, isSea ? 1 : IMPASSABLE_COST);
                    }
                }
                const auto makeProps = [&]() {
                    constexpr int V5910_TOWN_RAW_INC = 1000;
                    std::vector<PropertyFacts> out;
                    const auto addP = [&](int idx, TilePoint t, const QString & id) {
                        const bool isHq = (id == QStringLiteral("HQ"));
                        PropertyFacts p;
                        p.buildingIndex = idx;
                        p.x = t.x;
                        p.y = t.y;
                        p.buildingId = id;
                        p.objective = isHq ? ObjectiveKind::Headquarters : ObjectiveKind::None;
                        p.ownerId = 1;
                        p.visible = true;
                        p.baseIncome = isHq ? 0 : V5910_TOWN_RAW_INC;
                        p.incomePerTurn = isHq ? 0 : V5910_TOWN_RAW_INC;
                        p.rawIncomePerTurn = isHq ? 0 : V5910_TOWN_RAW_INC;
                        p.capturable = true;
                        out.push_back(p);
                    };
                    addP(0, V5910_ECITY1, QStringLiteral("TOWN"));
                    addP(1, V5910_ECITY2, QStringLiteral("TOWN"));
                    addP(2, V5910_EHQ, QStringLiteral("HQ"));
                    return out;
                };
                const std::vector<PropertyFacts> props = makeProps();

                // Day 1: both Infantry load into BLACK_BOAT and unload simultaneously at (10,5).
                {
                    auto locPtr = std::make_shared<CombatTerrain>();
                    CombatTerrain & loc = *locPtr;
                    loc.width = V5910_W;
                    loc.height = V5910_H;
                    loc.transporterRefresh = false;
                    loc.grids = {landG, seaG};
                    CombatPawn i1 = makePawn(V5910_ID_INF1, V5910_INF1_D1, V5910_INF_MOVE, INF_COST, false);
                    i1.capper = true;
                    CombatPawn i2 = makePawn(V5910_ID_INF2, V5910_INF2_D1, V5910_INF_MOVE, INF_COST, false);
                    i2.capper = true;
                    CombatPawn boat = makePawn(V5910_ID_BOAT, V5910_BOAT_D1, V5910_BOAT_MOVE, V5910_BOAT_COST, false);
                    boat.grid = 1;
                    boat.travelGrid = 1;
                    boat.transportCapacity = true;
                    boat.loadingPlace = 2;
                    boat.loadedUnitCount = 0;
                    boat.hasNativeWeapon = false;
                    boat.compatiblePassengerKis = {0, 1};
                    CombatPawn en = makePawn(V5910_ID_EN, V5910_EN_POS, 1, V5910_EN_CAP, true);
                    loc.units = {i1, i2, boat, en};
                    loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                    constexpr int V5910_EN_KI = 3;
                    loc.weapon = [](int atk, int def, int dist) -> double {
                        if (atk == V5910_EN_KI && (def == 0 || def == 1) && dist == 1)
                            return TANK_VS_INF;
                        return 0.0;
                    };

                    KnownUnit k1 = makeKnownUnit(V5910_INF1_D1, 0, V5910_INF_MOVE, 1, 1, true, true);
                    k1.canCapture = true;
                    k1.captureRate = UNIT_HP_STEPS;
                    KnownUnit k2 = makeKnownUnit(V5910_INF2_D1, 0, V5910_INF_MOVE, 1, 1, true, true);
                    k2.canCapture = true;
                    k2.captureRate = UNIT_HP_STEPS;
                    KnownUnit kBoat = makeKnownUnit(V5910_BOAT_D1, 0, V5910_BOAT_MOVE, 0, 0, false, false);
                    KnownUnit kEn = makeKnownUnit(V5910_EN_POS, 1, 1, 1, 1, true, true);
                    const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(V5910_W, V5910_H, {k1, k2, kBoat, kEn});

                    const auto makeLoadC = [&](int ki, TilePoint from) {
                        CandidateBundle w = makePosBundle(ki, from, from, INF_COST, FULL_HP);
                        CandidateBundle ld = makePosBundle(ki, from, V5910_BOAT_D1, INF_COST, FULL_HP);
                        ServiceFacts sf;
                        sf.serviceKind = ServiceActionKind::Load;
                        sf.partnerUnitId = 2;
                        sf.partnerKnowledgeIndex = 2;
                        sf.transportSlotsAvailable = 2;
                        ld.bundle.components.push_back(serviceComponent(sf));
                        return std::vector<CandidateBundle>{w, ld};
                    };
                    std::vector<CandidateBundle> i1Cands = makeLoadC(0, V5910_INF1_D1);
                    std::vector<CandidateBundle> i2Cands = makeLoadC(1, V5910_INF2_D1);
                    CandidateBundle bWait = makePosBundle(2, V5910_BOAT_D1, V5910_BOAT_D1, V5910_BOAT_COST, FULL_HP);
                    CandidateBundle bDual = makePosBundle(2, V5910_BOAT_D1, V5910_SHOAL, V5910_BOAT_COST, FULL_HP);
                    {
                        ServiceFacts sf1;
                        sf1.serviceKind = ServiceActionKind::Unload;
                        sf1.cargoSlot = 0;
                        sf1.cargoKnowledgeIndex = 0;
                        sf1.partnerUnitId = 0;
                        sf1.unloadTile = V5910_DROP1;
                        ServiceFacts sf2;
                        sf2.serviceKind = ServiceActionKind::Unload;
                        sf2.cargoSlot = 1;
                        sf2.cargoKnowledgeIndex = 1;
                        sf2.partnerUnitId = 1;
                        sf2.unloadTile = V5910_DROP2;
                        bDual.bundle.components.push_back(serviceComponent(sf1));
                        bDual.bundle.components.push_back(serviceComponent(sf2));
                    }
                    std::vector<CandidateBundle> bCands{bWait, bDual};

                    AssignmentInput in;
                    in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                    in.unitLinks = {{V5910_ID_INF1, V5910_INF1_D1}, {V5910_ID_INF2, V5910_INF2_D1}, {V5910_ID_BOAT, V5910_BOAT_D1}, {V5910_ID_EN, V5910_EN_POS}};
                    in.actors = {{0, V5910_ID_INF1, i1Cands}, {1, V5910_ID_INF2, i2Cands}, {2, V5910_ID_BOAT, bCands}};
                    TurnPlan tp;
                    const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, V5910_ID_INF1, i1Cands[0]));
                    tp.claimDestination(a0, V5910_INF1_D1);
                    const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, V5910_ID_INF2, i2Cands[0]));
                    tp.claimDestination(a1, V5910_INF2_D1);
                    const auto a2 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, V5910_ID_BOAT, bCands[0]));
                    tp.claimDestination(a2, V5910_BOAT_D1);
                    const std::vector<MasterActorSelection> sel{
                        {V5910_ID_INF1, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                        {V5910_ID_INF2, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                        {V5910_ID_BOAT, a2, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                    };
                    const auto built = buildMasterAssignmentProblem(in, {
                        .sessionIdentity = V5910_SESS1, .selections = sel,
                        .pIncumbentPlan = &tp, .incumbentExecutionOrder = tp.executionOrder().order,
                    });
                    const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                        .width = V5910_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                        .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = V5910_INF_MOVE,
                        .rowX = 0, .carried = 0, .columns = {},
                    });
                    const ReplyBoard board{.width = V5910_W, .height = V5910_H, .combat = locPtr};
                    std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                    loc.workLeft = &work;
                    const std::vector<int> start{0, 0, 0};
                    const std::vector<int> emptyFixed;
                    const auto res = optimizeUnifiedTeam(
                        *built.problem, know, field, props, loc, board, start, emptyFixed,
                        1, work, dummyHq, dummySlots, allowAll);
                    constexpr std::size_t V5910_ACTORS = 3;
                    expect(res.bestScore.valid && res.bestTeam.size() == V5910_ACTORS &&
                               res.bestTeam[0] == 1 && res.bestTeam[1] == 1 && res.bestTeam[2] == 1,
                           "v59_10(a): Ai test 2 Day 1 loads both Infantry into BLACK_BOAT and unloads both simultaneously");
                }

                // Day 2: both unloaded Infantry advance on the island toward 0-income HQ instead of reloading into BLACK_BOAT.
                {
                    auto locPtr = std::make_shared<CombatTerrain>();
                    CombatTerrain & loc = *locPtr;
                    loc.width = V5910_W;
                    loc.height = V5910_H;
                    loc.transporterRefresh = false;
                    loc.grids = {landG, seaG};
                    CombatPawn i1 = makePawn(V5910_ID_INF1, V5910_DROP1, V5910_INF_MOVE, INF_COST, false);
                    i1.capper = true;
                    CombatPawn i2 = makePawn(V5910_ID_INF2, V5910_DROP2, V5910_INF_MOVE, INF_COST, false);
                    i2.capper = true;
                    CombatPawn boat = makePawn(V5910_ID_BOAT, V5910_SHOAL, V5910_BOAT_MOVE, V5910_BOAT_COST, false);
                    boat.grid = 1;
                    boat.travelGrid = 1;
                    boat.transportCapacity = true;
                    boat.loadingPlace = 2;
                    boat.loadedUnitCount = 0;
                    boat.hasNativeWeapon = false;
                    boat.compatiblePassengerKis = {0, 1};
                    CombatPawn en = makePawn(V5910_ID_EN, V5910_EN_POS, 1, V5910_EN_CAP, true);
                    loc.units = {i1, i2, boat, en};
                    loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                    constexpr int V5910_EN_KI = 3;
                    loc.weapon = [](int atk, int def, int dist) -> double {
                        if (atk == V5910_EN_KI && (def == 0 || def == 1) && dist == 1)
                            return TANK_VS_INF;
                        return 0.0;
                    };

                    KnownUnit k1 = makeKnownUnit(V5910_DROP1, 0, V5910_INF_MOVE, 1, 1, true, true);
                    k1.canCapture = true;
                    k1.captureRate = UNIT_HP_STEPS;
                    KnownUnit k2 = makeKnownUnit(V5910_DROP2, 0, V5910_INF_MOVE, 1, 1, true, true);
                    k2.canCapture = true;
                    k2.captureRate = UNIT_HP_STEPS;
                    KnownUnit kBoat = makeKnownUnit(V5910_SHOAL, 0, V5910_BOAT_MOVE, 0, 0, false, false);
                    KnownUnit kEn = makeKnownUnit(V5910_EN_POS, 1, 1, 1, 1, true, true);
                    const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(V5910_W, V5910_H, {k1, k2, kBoat, kEn});

                    constexpr TilePoint V5910_ADV1{14, 5};
                    constexpr TilePoint V5910_ADV2{11, 4};
                    const auto makeD2Cands = [&](int ki, TilePoint from, TilePoint adv) {
                        CandidateBundle w = makePosBundle(ki, from, from, INF_COST, FULL_HP);
                        CandidateBundle a = makePosBundle(ki, from, adv, INF_COST, FULL_HP);
                        CandidateBundle ld = makePosBundle(ki, from, V5910_SHOAL, INF_COST, FULL_HP);
                        ServiceFacts sf;
                        sf.serviceKind = ServiceActionKind::Load;
                        sf.partnerUnitId = 2;
                        sf.partnerKnowledgeIndex = 2;
                        sf.transportSlotsAvailable = 2;
                        ld.bundle.components.push_back(serviceComponent(sf));
                        return std::vector<CandidateBundle>{w, a, ld};
                    };
                    std::vector<CandidateBundle> i1Cands = makeD2Cands(0, V5910_DROP1, V5910_ADV1);
                    std::vector<CandidateBundle> i2Cands = makeD2Cands(1, V5910_DROP2, V5910_ADV2);
                    std::vector<CandidateBundle> bCands{makePosBundle(2, V5910_SHOAL, V5910_SHOAL, V5910_BOAT_COST, FULL_HP)};

                    AssignmentInput in;
                    in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                    in.unitLinks = {{V5910_ID_INF1, V5910_DROP1}, {V5910_ID_INF2, V5910_DROP2}, {V5910_ID_BOAT, V5910_SHOAL}, {V5910_ID_EN, V5910_EN_POS}};
                    in.actors = {{0, V5910_ID_INF1, i1Cands}, {1, V5910_ID_INF2, i2Cands}, {2, V5910_ID_BOAT, bCands}};
                    TurnPlan tp;
                    const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, V5910_ID_INF1, i1Cands[0]));
                    tp.claimDestination(a0, V5910_DROP1);
                    const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, V5910_ID_INF2, i2Cands[0]));
                    tp.claimDestination(a1, V5910_DROP2);
                    const auto a2 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, V5910_ID_BOAT, bCands[0]));
                    tp.claimDestination(a2, V5910_SHOAL);
                    const std::vector<MasterActorSelection> sel{
                        {V5910_ID_INF1, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                        {V5910_ID_INF2, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                        {V5910_ID_BOAT, a2, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                    };
                    const auto built = buildMasterAssignmentProblem(in, {
                        .sessionIdentity = V5910_SESS2, .selections = sel,
                        .pIncumbentPlan = &tp, .incumbentExecutionOrder = tp.executionOrder().order,
                    });
                    const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                        .width = V5910_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                        .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = V5910_INF_MOVE,
                        .rowX = 0, .carried = 0, .columns = {},
                    });
                    const ReplyBoard board{.width = V5910_W, .height = V5910_H, .combat = locPtr};
                    std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                    loc.workLeft = &work;
                    const std::vector<int> start{0, 0, 0};
                    const std::vector<int> emptyFixed;
                    const auto res = optimizeUnifiedTeam(
                        *built.problem, know, field, props, loc, board, start, emptyFixed,
                        1, work, dummyHq, dummySlots, allowAll);
                    constexpr std::size_t V5910_ACTORS = 3;
                    expect(res.bestScore.valid && res.bestTeam.size() == V5910_ACTORS &&
                               res.bestTeam[0] == 1 && res.bestTeam[1] != 2,
                           "v59_10(b): Ai test 2 Day 2 advances on-foot toward 0-income HQ with zero Load/Unload ping-pong");
                }
            }

            // v59_11: Universal Proven Horizon Mission Accomplishment (effOperationalCost) for empty Lander, idle APC, & domain-useless Missile bait.
            {
                enum class V5911BaitKind
                {
                    EmptyLander,
                    IdleApc,
                    UselessMissile,
                    LoadedLander,
                };
                constexpr int V5911_W = 8;
                constexpr int V5911_H = 3;
                constexpr int V5911_SESS = 95911;
                constexpr int V5911_ID_TANK = 59111;
                constexpr int V5911_ID_BAIT = 59112;
                constexpr int V5911_ID_ARTY = 59113;
                constexpr int V5911_ID_CARGO = 59114;
                constexpr int V5911_ARTY_MIN_R = 2;
                constexpr int V5911_ARTY_MAX_R = 3;
                constexpr int V5911_ARTY_AMMO = 6;
                constexpr int V5911_MISSILE_MIN_R = 3;
                constexpr int V5911_MISSILE_MAX_R = 5;
                constexpr int V5911_CARGO_KI = 3;
                constexpr MilliFunds V5911_BAIT_COST = 12'000'000;
                constexpr MilliFunds V5911_ARTY_COST = 6'000'000;
                constexpr double V5911_LETHAL_DMG = 100.0;
                constexpr double V5911_ARTY_DMG = 70.0;
                constexpr TilePoint V5911_TANK_POS{3, 1};
                constexpr TilePoint V5911_BAIT_POS{2, 1};
                constexpr TilePoint V5911_ARTY_POS{4, 1};

                MobilityCostGrid g5911(V5911_W, V5911_H);
                for (int y = 0; y < V5911_H; ++y)
                    for (int x = 0; x < V5911_W; ++x)
                        g5911.setTileCost(x, y, 1);

                const auto chooseTargetVsBait = [&](V5911BaitKind kind) -> int {
                    const bool baitIsMissile = (kind == V5911BaitKind::UselessMissile);
                    const bool baitLoaded = (kind == V5911BaitKind::LoadedLander);
                    auto locPtr = std::make_shared<CombatTerrain>();
                    CombatTerrain & loc = *locPtr;
                    loc.width = V5911_W;
                    loc.height = V5911_H;
                    loc.grids = {g5911};
                    CombatPawn tank = makePawn(V5911_ID_TANK, V5911_TANK_POS, TANK_MOVE, TANK_COST, false);
                    CombatPawn bait = makePawn(V5911_ID_BAIT, V5911_BAIT_POS, TANK_MOVE, V5911_BAIT_COST, true);
                    if (baitIsMissile)
                    {
                        bait.hasNativeWeapon = true;
                        bait.ammoByWeapon = {V5911_ARTY_AMMO, 0};
                        bait.maxAmmoByWeapon = {V5911_ARTY_AMMO, 0};
                    }
                    else
                    {
                        bait.hasNativeWeapon = false;
                        bait.transportCapacity = true;
                        bait.supportsUnits = (kind == V5911BaitKind::IdleApc);
                        bait.autoRation = (kind == V5911BaitKind::IdleApc);
                        bait.loadingPlace = (kind == V5911BaitKind::IdleApc) ? 1 : 2;
                        bait.loadedUnitCount = baitLoaded ? 1 : 0;
                        bait.loadedCargoCost = baitLoaded ? TANK_COST : 0;
                    }
                    CombatPawn arty = makePawn(V5911_ID_ARTY, V5911_ARTY_POS, TANK_MOVE, V5911_ARTY_COST, true);
                    arty.ammoByWeapon = {V5911_ARTY_AMMO, 0};
                    arty.maxAmmoByWeapon = {V5911_ARTY_AMMO, 0};
                    loc.units = {tank, bait, arty};
                    if (baitLoaded)
                    {
                        CombatPawn cargo = makePawn(V5911_ID_CARGO, INVALID_TILE, TANK_MOVE, TANK_COST, true);
                        cargo.present = false;
                        cargo.carrierKnowledgeIndex = 1;
                        loc.units.push_back(cargo);
                        loc.units[1].loadedCargoKis = {V5911_CARGO_KI};
                    }
                    loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                    loc.weapon = [&](int atk, int def, int dist) -> double {
                        if (atk == 0 && (def == 1 || def == 2) && dist == 1) return V5911_LETHAL_DMG;
                        if (atk == 2 && def == 0 && dist >= V5911_ARTY_MIN_R && dist <= V5911_ARTY_MAX_R)
                            return V5911_ARTY_DMG;
                        return 0.0;
                    };
                    loc.ownFire = [=](int, TilePoint, int, double, double, std::array<int, 2>) {
                        return OwnFireReport{.damage = V5911_LETHAL_DMG, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                    };
                    std::vector<KnownUnit> kUnits{
                        makeKnownUnit(V5911_TANK_POS, 0, TANK_MOVE, 1, 1, true, true),
                        makeKnownUnit(V5911_BAIT_POS, 1, TANK_MOVE, baitIsMissile ? V5911_MISSILE_MIN_R : 0,
                                      baitIsMissile ? V5911_MISSILE_MAX_R : 0, baitIsMissile, false),
                        makeKnownUnit(V5911_ARTY_POS, 1, TANK_MOVE, V5911_ARTY_MIN_R, V5911_ARTY_MAX_R, true, false),
                    };
                    if (baitLoaded)
                    {
                        KnownUnit kCargo = makeKnownUnit(V5911_BAIT_POS, 1, TANK_MOVE, 1, 1, true, true);
                        kCargo.carrier = 1;
                        kUnits.push_back(kCargo);
                    }
                    const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(V5911_W, V5911_H, kUnits);

                    CandidateBundle tWait = makePosBundle(0, V5911_TANK_POS, V5911_TANK_POS, TANK_COST, FULL_HP);
                    const auto makeKill = [&](int tgtKi, TilePoint tgtPos, MilliFunds tgtCost) {
                        CandidateBundle f = makePosBundle(0, V5911_TANK_POS, V5911_TANK_POS, TANK_COST, FULL_HP);
                        FireFacts ff;
                        ff.targetUnitId = tgtKi;
                        ff.targetTile = tgtPos;
                        ff.targetReplacementCost = tgtCost;
                        ff.targetHpSteps = UNIT_HP_STEPS;
                        ff.targetRealHp = FULL_HP;
                        ff.damageSteps = UNIT_HP_STEPS;
                        ff.counterSteps = 0;
                        ff.isolated = OwnFireReport{.damage = V5911_LETHAL_DMG, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                        f.bundle.components.push_back(fireComponent(ff));
                        return f;
                    };
                    std::vector<CandidateBundle> tCands{
                        tWait,
                        makeKill(1, V5911_BAIT_POS, V5911_BAIT_COST),
                        makeKill(2, V5911_ARTY_POS, V5911_ARTY_COST),
                    };
                    AssignmentInput in;
                    in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                    in.unitLinks = {{V5911_ID_TANK, V5911_TANK_POS}, {V5911_ID_BAIT, V5911_BAIT_POS}, {V5911_ID_ARTY, V5911_ARTY_POS}};
                    if (baitLoaded)
                        in.unitLinks.push_back({NO_UNIT, INVALID_TILE});
                    in.actors = {{0, V5911_ID_TANK, tCands}};
                    TurnPlan tp;
                    const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, V5911_ID_TANK, tCands[0]));
                    tp.claimDestination(a0, V5911_TANK_POS);
                    const std::vector<MasterActorSelection> sel{{V5911_ID_TANK, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
                    const auto built = buildMasterAssignmentProblem(in, {
                        .sessionIdentity = V5911_SESS, .selections = sel,
                        .pIncumbentPlan = &tp, .incumbentExecutionOrder = tp.executionOrder().order,
                    });
                    const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                        .width = V5911_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                        .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = TANK_MOVE,
                        .rowX = 0, .carried = 0, .columns = {},
                    });
                    const ReplyBoard board{.width = V5911_W, .height = V5911_H, .combat = locPtr};
                    std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                    loc.workLeft = &work;
                    const std::vector<PropertyFacts> noProps;
                    const std::vector<int> start{0};
                    const std::vector<int> emptyFixed;
                    const auto res = optimizeUnifiedTeam(
                        *built.problem, know, field, noProps, loc, board, start, emptyFixed,
                        1, work, dummyHq, dummySlots, allowAll);
                    return res.bestTeam.empty() ? -1 : res.bestTeam[0];
                };

                expect(chooseTargetVsBait(V5911BaitKind::EmptyLander) == 2 &&
                           chooseTargetVsBait(V5911BaitKind::IdleApc) == 2 &&
                           chooseTargetVsBait(V5911BaitKind::UselessMissile) == 2 &&
                           chooseTargetVsBait(V5911BaitKind::LoadedLander) == 1,
                       "v59_11: effOperationalCost targets active single-weapon Artillery over empty Lander, idle APC, and 0-air Missile, while prioritizing loaded Lander");
            }

            // v59_12: ServiceActionKind::Missile AoE valuation launches silo rocket onto enemy Tank cluster over ACTION_WAIT.
            {
                constexpr int V5912_W = 10;
                constexpr int V5912_H = 3;
                constexpr int V5912_SESS = 95912;
                constexpr int V5912_ID_INF = 59121;
                constexpr int V5912_ID_E1 = 59122;
                constexpr int V5912_ID_E2 = 59123;
                constexpr int V5912_INF_MOVE = 3;
                constexpr TilePoint V5912_INF_POS{1, 1};
                constexpr TilePoint V5912_SILO_POS{2, 1};
                constexpr TilePoint V5912_TGT_POS{7, 1};
                constexpr TilePoint V5912_E2_POS{8, 1};

                MobilityCostGrid g5912(V5912_W, V5912_H);
                for (int y = 0; y < V5912_H; ++y)
                    for (int x = 0; x < V5912_W; ++x)
                        g5912.setTileCost(x, y, 1);
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = V5912_W;
                loc.height = V5912_H;
                loc.grids = {g5912};
                CombatPawn inf = makePawn(V5912_ID_INF, V5912_INF_POS, V5912_INF_MOVE, INF_COST, false);
                inf.capper = true;
                CombatPawn e1 = makePawn(V5912_ID_E1, V5912_TGT_POS, TANK_MOVE, TANK_COST, true);
                CombatPawn e2 = makePawn(V5912_ID_E2, V5912_E2_POS, TANK_MOVE, TANK_COST, true);
                loc.units = {inf, e1, e2};
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [](int, int, int) { return 0.0; };
                KnownUnit kInf = makeKnownUnit(V5912_INF_POS, 0, V5912_INF_MOVE, 1, 1, true, true);
                kInf.canCapture = true;
                kInf.captureRate = UNIT_HP_STEPS;
                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(V5912_W, V5912_H, {
                    kInf,
                    makeKnownUnit(V5912_TGT_POS, 1, TANK_MOVE, 1, 1, true, true),
                    makeKnownUnit(V5912_E2_POS, 1, TANK_MOVE, 1, 1, true, true),
                });
                PropertyFacts silo;
                silo.buildingIndex = 0;
                silo.x = V5912_SILO_POS.x;
                silo.y = V5912_SILO_POS.y;
                silo.buildingId = QStringLiteral("SILO_ROCKET");
                silo.ownerId = NO_OWNER;
                silo.visible = true;
                silo.capturable = false;
                const std::vector<PropertyFacts> props{silo};

                CandidateBundle infWait = makePosBundle(0, V5912_INF_POS, V5912_INF_POS, INF_COST, FULL_HP);
                CandidateBundle infMissile = makePosBundle(0, V5912_INF_POS, V5912_SILO_POS, INF_COST, FULL_HP);
                {
                    ServiceFacts sf;
                    sf.serviceKind = ServiceActionKind::Missile;
                    sf.missileTargetTile = V5912_TGT_POS;
                    sf.missileSpecialDestruction = false;
                    infMissile.bundle.components.push_back(serviceComponent(sf));
                }
                std::vector<CandidateBundle> infCands{infWait, infMissile};
                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{V5912_ID_INF, V5912_INF_POS}, {V5912_ID_E1, V5912_TGT_POS}, {V5912_ID_E2, V5912_E2_POS}};
                in.actors = {{0, V5912_ID_INF, infCands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, V5912_ID_INF, infCands[0]));
                tp.claimDestination(a0, V5912_INF_POS);
                const std::vector<MasterActorSelection> sel{{V5912_ID_INF, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = V5912_SESS, .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = tp.executionOrder().order,
                });
                const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = V5912_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                    .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = V5912_INF_MOVE,
                    .rowX = 0, .carried = 0, .columns = {},
                });
                const ReplyBoard board{.width = V5912_W, .height = V5912_H, .combat = locPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                loc.workLeft = &work;
                const std::vector<int> start{0};
                const std::vector<int> emptyFixed;
                const auto res = optimizeUnifiedTeam(
                    *built.problem, know, field, props, loc, board, start, emptyFixed,
                    1, work, dummyHq, dummySlots, allowAll);
                expect(res.bestScore.valid && res.bestTeam.size() == 1 && res.bestTeam[0] == 1,
                       "v59_12: Infantry launches SILO_ROCKET (ServiceActionKind::Missile) onto 2-Tank enemy cluster over ACTION_WAIT");
            }

            // v59_13: UnifiedProduction exact turn-stepped movement across multi-cost terrain (Mountains & Reefs).
            {
                constexpr int V5913_W = 8;
                constexpr int V5913_H = 1;
                constexpr int V5913_INF_MP = 3;
                constexpr int V5913_SHIP_MP = 5;
                constexpr int V5913_MTN_COUNT = 3;
                constexpr int V5913_REEF_COUNT = 5;
                constexpr int V5913_EXPECT_MTN_TURNS = 3;
                constexpr int V5913_EXPECT_REEF_TURNS = 3;

                MobilityCostGrid mtnG(V5913_W, V5913_H);
                MobilityCostGrid reefG(V5913_W, V5913_H);
                for (int x = 0; x < V5913_W; ++x)
                {
                    mtnG.setTileCost(x, 0, (x >= 1 && x <= V5913_MTN_COUNT) ? 2 : 1);
                    reefG.setTileCost(x, 0, (x >= 1 && x <= V5913_REEF_COUNT) ? 2 : 1);
                }
                const auto mtnFwd = buildTurnSteppedTurns(mtnG, {0, 0}, V5913_INF_MP);
                const std::array<TilePoint, 1> mtnGoal{TilePoint{V5913_MTN_COUNT, 0}};
                const auto mtnRev = buildReverseTurnSteppedTurns(mtnG, mtnGoal, 0, 0, V5913_INF_MP);
                const auto reefFwd = buildTurnSteppedTurns(reefG, {0, 0}, V5913_SHIP_MP);
                const std::array<TilePoint, 1> reefGoal{TilePoint{V5913_REEF_COUNT, 0}};
                const auto reefRev = buildReverseTurnSteppedTurns(reefG, reefGoal, 0, 0, V5913_SHIP_MP);
                expect(mtnFwd[static_cast<std::size_t>(V5913_MTN_COUNT)] == V5913_EXPECT_MTN_TURNS &&
                           mtnRev[0] == V5913_EXPECT_MTN_TURNS &&
                           reefFwd[static_cast<std::size_t>(V5913_REEF_COUNT)] == V5913_EXPECT_REEF_TURNS &&
                           reefRev[0] == V5913_EXPECT_REEF_TURNS,
                       "v59_13: buildTurnSteppedTurns and buildReverseTurnSteppedTurns match exact multi-cost Mountain/Reef turn counts");
            }
    }
}
