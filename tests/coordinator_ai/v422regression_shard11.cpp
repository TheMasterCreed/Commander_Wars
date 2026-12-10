#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O0,no-var-tracking,no-var-tracking-assignments")
#endif
#include "tests/coordinator_ai/v422regression_common.h"

namespace V422RegressionTests
{
    void runShard11(ExpectFn expect)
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

            // v58_3: General B=2 blockers, K=4 killers wallbreak (proving zero 1-blocker and zero 3-killer caps).
            {
                constexpr int WB_W = 8;
                constexpr int WB_H = 3;
                constexpr int SESS_WB = 9583;
                constexpr int ID_K0 = 58301;
                constexpr int ID_K1 = 58302;
                constexpr int ID_K2 = 58303;
                constexpr int ID_K3 = 58304;
                constexpr int ID_MOVER = 58305;
                constexpr int ID_E1 = 58306;
                constexpr int ID_E2 = 58307;
                constexpr int KI_K0 = 0;
                constexpr int KI_K1 = 1;
                constexpr int KI_K2 = 2;
                constexpr int KI_K3 = 3;
                constexpr int KI_MOVER = 4;
                constexpr int KI_E1 = 5;
                constexpr int KI_E2 = 6;
                constexpr MilliFunds MD_COST_WB = 16'000'000;
                constexpr int RAW_PRIZE_INC = 20000;
                constexpr MilliFunds PRIZE_INC_WB = 20'000'000;
                constexpr std::int32_t HALF_HP_STEPS = 5;
                constexpr std::int32_t HEAVY_CTR_STEPS = 9;
                constexpr double HALF_HP_DMG = 50.0;
                constexpr double HEAVY_CTR_DMG = 90.0;
                constexpr TilePoint K0_POS{2, 0};
                constexpr TilePoint K1_POS{3, 1};
                constexpr TilePoint K2_POS{4, 1};
                constexpr TilePoint K3_POS{5, 0};
                constexpr TilePoint M_POS{1, 0};
                constexpr TilePoint E1_POS{3, 0};
                constexpr TilePoint E2_POS{4, 0};
                constexpr TilePoint PRIZE_TILE{6, 0};

                MobilityCostGrid wbG(WB_W, WB_H);
                for (int y = 0; y < WB_H; ++y)
                    for (int x = 0; x < WB_W; ++x)
                        wbG.setTileCost(x, y, 1);
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = WB_W;
                loc.height = WB_H;
                loc.grids = {wbG};
                CombatPawn pK0 = makePawn(ID_K0, K0_POS, TANK_MOVE, MD_COST_WB, false);
                CombatPawn pK1 = makePawn(ID_K1, K1_POS, TANK_MOVE, MD_COST_WB, false);
                CombatPawn pK2 = makePawn(ID_K2, K2_POS, TANK_MOVE, MD_COST_WB, false);
                CombatPawn pK3 = makePawn(ID_K3, K3_POS, TANK_MOVE, MD_COST_WB, false);
                CombatPawn pM = makePawn(ID_MOVER, M_POS, CAP_MOVE, INF_COST, false);
                pM.capper = true;
                CombatPawn pE1 = makePawn(ID_E1, E1_POS, 1, INF_COST, true);
                CombatPawn pE2 = makePawn(ID_E2, E2_POS, 1, INF_COST, true);
                loc.units = {pK0, pK1, pK2, pK3, pM, pE1, pE2};
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [](int atk, int def, int dist) -> double {
                    if (dist != 1 || atk == def) return 0.0;
                    if (atk <= KI_K3 && def >= KI_E1) return HALF_HP_DMG;
                    return 0.0;
                };
                loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) {
                    return OwnFireReport{.damage = HALF_HP_DMG, .counter = HEAVY_CTR_DMG, .weapon = 0, .counterWeapon = 0};
                };

                KnownUnit kK0 = makeKnownUnit(K0_POS, 0, TANK_MOVE, 1, 1, true, true);
                KnownUnit kK1 = makeKnownUnit(K1_POS, 0, TANK_MOVE, 1, 1, true, true);
                KnownUnit kK2 = makeKnownUnit(K2_POS, 0, TANK_MOVE, 1, 1, true, true);
                KnownUnit kK3 = makeKnownUnit(K3_POS, 0, TANK_MOVE, 1, 1, true, true);
                KnownUnit kM = makeKnownUnit(M_POS, 0, CAP_MOVE, 1, 1, true, true);
                kM.canCapture = true;
                kM.captureRate = UNIT_HP_STEPS;
                KnownUnit kE1 = makeKnownUnit(E1_POS, 1, 1, 1, 1, true, true);
                KnownUnit kE2 = makeKnownUnit(E2_POS, 1, 1, 1, 1, true, true);
                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(
                    WB_W, WB_H, {kK0, kK1, kK2, kK3, kM, kE1, kE2});

                PropertyFacts prize;
                prize.buildingIndex = 0;
                prize.x = PRIZE_TILE.x;
                prize.y = PRIZE_TILE.y;
                prize.buildingId = QStringLiteral("TOWN");
                prize.ownerId = NO_OWNER;
                prize.visible = true;
                prize.baseIncome = RAW_PRIZE_INC;
                prize.incomePerTurn = RAW_PRIZE_INC;
                prize.rawIncomePerTurn = RAW_PRIZE_INC;
                prize.capturable = true;
                const std::vector<PropertyFacts> props{prize};

                const auto makeKillerCands = [&](int ki, TilePoint pos, int targetKi, TilePoint targetPos) {
                    CandidateBundle waitB = makePosBundle(ki, pos, pos, MD_COST_WB, FULL_HP);
                    CandidateBundle fireB = makePosBundle(ki, pos, pos, MD_COST_WB, FULL_HP);
                    FireFacts ff;
                    ff.targetUnitId = targetKi;
                    ff.targetTile = targetPos;
                    ff.targetReplacementCost = INF_COST;
                    ff.targetHpSteps = UNIT_HP_STEPS;
                    ff.targetRealHp = FULL_HP;
                    ff.damageSteps = HALF_HP_STEPS;
                    ff.counterSteps = HEAVY_CTR_STEPS;
                    ff.isolated = OwnFireReport{.damage = HALF_HP_DMG, .counter = HEAVY_CTR_DMG, .weapon = 0, .counterWeapon = 0};
                    fireB.bundle.components.push_back(fireComponent(ff));
                    return std::vector<CandidateBundle>{waitB, fireB};
                };
                std::vector<CandidateBundle> k0Cands = makeKillerCands(KI_K0, K0_POS, KI_E1, E1_POS);
                std::vector<CandidateBundle> k1Cands = makeKillerCands(KI_K1, K1_POS, KI_E1, E1_POS);
                std::vector<CandidateBundle> k2Cands = makeKillerCands(KI_K2, K2_POS, KI_E2, E2_POS);
                std::vector<CandidateBundle> k3Cands = makeKillerCands(KI_K3, K3_POS, KI_E2, E2_POS);
                CandidateBundle mWait = makePosBundle(KI_MOVER, M_POS, M_POS, INF_COST, FULL_HP);
                CandidateBundle mBreak = makePosBundle(KI_MOVER, M_POS, PRIZE_TILE, INF_COST, FULL_HP);
                {
                    CaptureFacts cf;
                    cf.income = {PRIZE_INC_WB, 0};
                    cf.ownerBefore = OwnerSign::Neutral;
                    cf.ownerAfter = OwnerSign::Ours;
                    cf.turnsUntilOwned = 0;
                    mBreak.bundle.components.push_back(captureComponent(cf));
                    mBreak.requiredKilledEnemyIds = {ID_E1, ID_E2};
                    mBreak.requiredKilledKnowledgeIndices = {KI_E1, KI_E2};
                }
                std::vector<CandidateBundle> mCands{mWait, mBreak};

                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {
                    {ID_K0, K0_POS}, {ID_K1, K1_POS}, {ID_K2, K2_POS}, {ID_K3, K3_POS},
                    {ID_MOVER, M_POS}, {ID_E1, E1_POS}, {ID_E2, E2_POS},
                };
                in.actors = {
                    {KI_K0, ID_K0, k0Cands}, {KI_K1, ID_K1, k1Cands},
                    {KI_K2, ID_K2, k2Cands}, {KI_K3, ID_K3, k3Cands},
                    {KI_MOVER, ID_MOVER, mCands},
                };
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_K0, k0Cands[0]));
                tp.claimDestination(a0, K0_POS);
                const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_K1, k1Cands[0]));
                tp.claimDestination(a1, K1_POS);
                const auto a2 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_K2, k2Cands[0]));
                tp.claimDestination(a2, K2_POS);
                const auto a3 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_K3, k3Cands[0]));
                tp.claimDestination(a3, K3_POS);
                const auto a4 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_MOVER, mCands[0]));
                tp.claimDestination(a4, M_POS);
                const std::vector<MasterActorSelection> sel{
                    {ID_K0, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                    {ID_K1, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                    {ID_K2, a2, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                    {ID_K3, a3, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                    {ID_MOVER, a4, 0, MasterActorRole::Mutable, 0},
                };
                const auto ord = tp.executionOrder().order;
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = SESS_WB, .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                });
                expect(built.problem.has_value(), "v58_3(a): B=2 K=4 wallbreak problem builds");
                if (built.problem)
                {
                    const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                        .width = WB_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                        .points = UNIT_HP_STEPS, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                        .rowX = M_POS.x, .carried = 0, .wallX = E1_POS.x,
                        .columns = {{PRIZE_TILE.x, PRIZE_INC_WB, OwnerSign::Neutral}},
                    });
                    const ReplyBoard board{.width = WB_W, .height = WB_H, .combat = locPtr};
                    std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                    loc.workLeft = &work;
                    const std::vector<int> start{0, 0, 0, 0, 0};
                    const std::vector<int> emptyFixed;
                    const auto res = optimizeUnifiedTeam(
                        *built.problem, know, field, props, loc, board, start, emptyFixed,
                        1, work, dummyHq, dummySlots, allowAll);
                    constexpr std::size_t EXPECTED_WB_ACTORS = 5;
                    expect(res.bestScore.valid && res.bestTeam.size() == EXPECTED_WB_ACTORS &&
                               res.bestTeam[0] == 1 && res.bestTeam[1] == 1 &&
                               res.bestTeam[2] == 1 && res.bestTeam[3] == 1 &&
                               res.bestTeam[4] == 1,
                           "v58_3(b): B=2 K=4 wallbreak kills both blockers with 4 killers to unlock breakthrough capture");
                }
            }

            // v58_4: Empty explicit transportableTemplateIndices (hasExplicitTransportList=true) never treats ground vehicles as ferryable.
            {
                constexpr int EX_W = 12;
                constexpr int EX_H = 5;
                constexpr int EX_SEA_MIN_X = 4;
                constexpr int EX_SEA_MAX_X = 6;
                constexpr int EX_PORT_X = 3;
                constexpr int EX_SHOAL_X = 7;
                constexpr int EX_ROW_Y = 2;
                constexpr int EX_HORIZON = 10;
                constexpr int EX_BOAT_MOVE = 7;
                constexpr int UNIT_TYPE_GROUND_EX = 1;
                constexpr int UNIT_TYPE_NAVAL_EX = 16;
                constexpr MilliFunds BOAT_COST_EX = 7'500'000;
                constexpr MilliFunds BUDGET_EX = 15'000'000;
                constexpr MilliFunds INCOME_EX = 12'000'000;
                constexpr MilliFunds ENEMY_THREAT_EX = 2'000'000;
                constexpr double TANK_VS_TANK_EX = 55.0;

                MobilityCostGrid landG(EX_W, EX_H);
                MobilityCostGrid seaG(EX_W, EX_H);
                for (int y = 0; y < EX_H; ++y)
                {
                    for (int x = 0; x < EX_W; ++x)
                    {
                        const bool isSea = x >= EX_SEA_MIN_X && x <= EX_SEA_MAX_X;
                        const bool isCoast = x == EX_PORT_X || x == EX_SHOAL_X;
                        landG.setTileCost(x, y, isSea ? IMPASSABLE_COST : 1);
                        seaG.setTileCost(x, y, (isSea || isCoast) ? 1 : IMPASSABLE_COST);
                    }
                }
                const auto makeBoatInput = [&](bool explicitEmpty) {
                    ProductionModelInput inp;
                    inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                    inp.width = EX_W;
                    inp.height = EX_H;
                    inp.horizonTurns = EX_HORIZON;
                    inp.currentFunds = BUDGET_EX;
                    inp.nextTurnIncome = INCOME_EX;
                    inp.grids = {landG, seaG};

                    ProductionUnitTemplate tankT;
                    tankT.unitId = QStringLiteral("LIGHT_TANK");
                    tankT.cost = TANK_COST;
                    tankT.movementPoints = TANK_MOVE;
                    tankT.hasWeapons = true;
                    tankT.unitType = UNIT_TYPE_GROUND_EX;
                    tankT.gridId = 0;
                    tankT.baseDamageVsEnemy = {TANK_VS_TANK_EX};
                    tankT.returnDamageFromEnemy = {TANK_VS_TANK_EX};

                    ProductionUnitTemplate boatT;
                    boatT.unitId = QStringLiteral("BLACK_BOAT");
                    boatT.cost = BOAT_COST_EX;
                    boatT.movementPoints = EX_BOAT_MOVE;
                    boatT.isTransporter = true;
                    boatT.loadingPlace = 2;
                    boatT.hasExplicitTransportList = explicitEmpty;
                    if (!explicitEmpty)
                        boatT.transportableTemplateIndices = {0};
                    boatT.unitType = UNIT_TYPE_NAVAL_EX;
                    boatT.gridId = 1;
                    boatT.baseDamageVsEnemy = {-1.0};
                    boatT.returnDamageFromEnemy = {0.0};

                    inp.templates = {tankT, boatT};
                    inp.sites.push_back(UnifiedProductionSite{
                        .tile = {1, EX_ROW_Y}, .owner = OwnerSign::Ours,
                        .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}});
                    inp.sites.push_back(UnifiedProductionSite{
                        .tile = {EX_PORT_X, EX_ROW_Y}, .owner = OwnerSign::Ours,
                        .buildingId = QStringLiteral("HARBOUR"), .buildableTemplateIndices = {1}});
                    inp.friendlyTransports.push_back(ProductionFriendlyTransport{
                        .tile = {EX_PORT_X, EX_ROW_Y - 1}, .templateIndex = 1, .loadingPlace = 2, .loadedCount = 0});
                    inp.friendlyPassengers.push_back(ProductionFriendlyPassenger{
                        .tile = {1, EX_ROW_Y - 1}, .gridId = 0, .movementPoints = TANK_MOVE,
                        .canCapture = false, .captureRate = 0, .hasWeapons = true,
                        .liveCapital = TANK_COST, .templateIndex = 0});
                    constexpr int ENEMY_X_EX = 9;
                    inp.enemies.push_back(ProductionEnemyUnit{
                        .tile = {ENEMY_X_EX, EX_ROW_Y}, .gridId = 0, .replacementCost = TANK_COST,
                        .hp = UNIFIED_PROD_FULL_HP, .movementPoints = TANK_MOVE,
                        .perTurnThreat = ENEMY_THREAT_EX, .unitType = UNIT_TYPE_GROUND_EX});
                    return inp;
                };

                const std::array<TilePoint, 1> openFac{TilePoint{1, EX_ROW_Y}};
                const std::array<TilePoint, 1> openPort{TilePoint{EX_PORT_X, EX_ROW_Y}};
                UnifiedProductionModel modelEmpty(makeBoatInput(true));
                const ProductionPlan facPlanEmpty = modelEmpty.planBuilds(openFac, BUDGET_EX);
                const ProductionPlan portPlanEmpty = modelEmpty.planBuilds(openPort, BUDGET_EX);
                const MilliFunds emptyTankGain = facPlanEmpty.orders.empty() ? 0 : facPlanEmpty.orders.front().combatGain;
                const MilliFunds emptyBoatGain = portPlanEmpty.orders.empty() ? 0 : portPlanEmpty.orders.front().transportGain;

                UnifiedProductionModel modelLander(makeBoatInput(false));
                const ProductionPlan facPlanLander = modelLander.planBuilds(openFac, BUDGET_EX);
                const MilliFunds landerTankGain = facPlanLander.orders.empty() ? 0 : facPlanLander.orders.front().combatGain;
                expect(emptyTankGain == 0 && emptyBoatGain == 0 && landerTankGain > 0,
                       "v58_4: hasExplicitTransportList=true with empty list never treats ground tanks as ferryable off a sea-locked island");
            }

            // v59_1: Multi-domain waiting ground transport boosts capperGain when live foot capper is claimedOnFoot.
            {
                constexpr int V591_W = 16;
                constexpr int V591_H = 3;
                constexpr int V591_ROW = 1;
                constexpr int V591_HORIZON = 10;
                constexpr int V591_INF_MOVE = 3;
                constexpr int V591_APC_MOVE = 6;
                constexpr int V591_PROP_X = 12;
                constexpr int V591_ENEMY_CAP_TURN = 4;
                constexpr int V591_UNIT_TYPE_GROUND = 1;
                constexpr MilliFunds V591_APC_COST = 5'000'000;
                constexpr MilliFunds V591_BUDGET = 6'000'000;
                constexpr MilliFunds V591_INCOME = 4'000'000;
                constexpr MilliFunds V591_PROP_INC = 1'000'000;

                MobilityCostGrid g591(V591_W, V591_H);
                for (int y = 0; y < V591_H; ++y)
                    for (int x = 0; x < V591_W; ++x)
                        g591.setTileCost(x, y, 1);

                const auto makeV591Input = [&](bool withWaitingApc) {
                    ProductionModelInput inp;
                    inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                    inp.width = V591_W;
                    inp.height = V591_H;
                    inp.horizonTurns = V591_HORIZON;
                    inp.currentFunds = V591_BUDGET;
                    inp.nextTurnIncome = V591_INCOME;
                    inp.grids = {g591};

                    ProductionUnitTemplate infT;
                    infT.unitId = QStringLiteral("INFANTRY");
                    infT.cost = INF_COST;
                    infT.movementPoints = V591_INF_MOVE;
                    infT.canCapture = true;
                    infT.captureRate = UNIT_HP_STEPS;
                    infT.unitType = V591_UNIT_TYPE_GROUND;
                    infT.gridId = 0;

                    ProductionUnitTemplate apcT;
                    apcT.unitId = QStringLiteral("APC");
                    apcT.cost = V591_APC_COST;
                    apcT.movementPoints = V591_APC_MOVE;
                    apcT.isTransporter = true;
                    apcT.loadingPlace = 1;
                    apcT.hasExplicitTransportList = true;
                    apcT.transportableTemplateIndices = {0};
                    apcT.unitType = V591_UNIT_TYPE_GROUND;
                    apcT.gridId = 0;

                    inp.templates = {infT, apcT};
                    inp.sites.push_back(UnifiedProductionSite{
                        .tile = {1, V591_ROW}, .owner = OwnerSign::Ours,
                        .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1}});
                    inp.properties.push_back(ProductionCapturableProperty{
                        .tile = {V591_PROP_X, V591_ROW}, .income = V591_PROP_INC,
                        .owner = OwnerSign::Neutral, .enemyCapperTurn = V591_ENEMY_CAP_TURN});
                    inp.friendlyPassengers.push_back(ProductionFriendlyPassenger{
                        .tile = {0, V591_ROW}, .gridId = 0, .movementPoints = V591_INF_MOVE,
                        .canCapture = true, .captureRate = UNIT_HP_STEPS, .hasWeapons = false,
                        .liveCapital = INF_COST, .templateIndex = 0, .claimedOnFoot = true});
                    if (withWaitingApc)
                    {
                        inp.friendlyTransports.push_back(ProductionFriendlyTransport{
                            .tile = {2, V591_ROW}, .templateIndex = 1, .loadingPlace = 1, .loadedCount = 0});
                    }
                    return inp;
                };

                const std::array<TilePoint, 1> openFac{TilePoint{1, V591_ROW}};
                UnifiedProductionModel modelNoApc(makeV591Input(false));
                UnifiedProductionModel modelWithApc(makeV591Input(true));
                const ProductionPlan planNoApc = modelNoApc.planBuilds(openFac, V591_BUDGET);
                const ProductionPlan planWithApc = modelWithApc.planBuilds(openFac, V591_BUDGET);
                const MilliFunds gainNoApc = planNoApc.orders.empty() ? 0 : planNoApc.orders.front().capperGain;
                const MilliFunds gainWithApc = planWithApc.orders.empty() ? 0 : planWithApc.orders.front().capperGain;
                expect(gainWithApc > gainNoApc,
                       "v59_1: waiting empty ground APC boosts capperGain even when a live capper is claimedOnFoot");
            }

            // v59_2: Armed enemy striker defending enemy HQ interdicts unescorted loaded transport capper drop.
            {
                constexpr int V592_W = 10;
                constexpr int V592_H = 3;
                constexpr int V592_SESS = 9592;
                constexpr int V592_ID_TR = 59201;
                constexpr int V592_ID_PASS = 59202;
                constexpr int V592_ID_EN = 59203;
                constexpr int V592_TR_MOVE = 6;
                constexpr int V592_INF_MOVE = 3;
                constexpr int V592_RAW_INC = 1000;
                constexpr MilliFunds V592_THELI_COST = 5'000'000;
                constexpr double V592_TANK_VS_INF = 75.0;
                constexpr TilePoint V592_TR_POS{2, 1};
                constexpr TilePoint V592_EHQ_POS{6, 1};
                constexpr TilePoint V592_EN_POS{7, 1};

                MobilityCostGrid g592(V592_W, V592_H);
                for (int y = 0; y < V592_H; ++y)
                    for (int x = 0; x < V592_W; ++x)
                        g592.setTileCost(x, y, 1);

                const auto evalHqTransportVal = [&](bool withDefender) -> MilliFunds {
                    auto locPtr = std::make_shared<CombatTerrain>();
                    CombatTerrain & loc = *locPtr;
                    loc.width = V592_W;
                    loc.height = V592_H;
                    loc.grids = {g592};
                    CombatPawn tr = makePawn(V592_ID_TR, V592_TR_POS, V592_TR_MOVE, V592_THELI_COST, false);
                    tr.transportCapacity = true;
                    tr.loadingPlace = 1;
                    tr.loadedUnitCount = 1;
                    tr.loadedCargoKis = {1};
                    tr.hasNativeWeapon = false;
                    CombatPawn cargo = makePawn(V592_ID_PASS, INVALID_TILE, V592_INF_MOVE, INF_COST, false);
                    cargo.present = false;
                    cargo.capper = true;
                    loc.units = {tr, cargo};
                    if (withDefender)
                    {
                        CombatPawn en = makePawn(V592_ID_EN, V592_EN_POS, TANK_MOVE, TANK_COST, true);
                        loc.units.push_back(en);
                    }
                    loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                    loc.weapon = [&](int atk, int def, int dist) -> double {
                        if (withDefender && atk == 2 && def == 1 && dist == 1)
                            return V592_TANK_VS_INF;
                        return 0.0;
                    };
                    std::vector<KnownUnit> kUnits{
                        makeKnownUnit(V592_TR_POS, 0, V592_TR_MOVE, 0, 0, false, false),
                        makeKnownUnit(V592_TR_POS, 0, V592_INF_MOVE, 1, 1, true, true),
                    };
                    kUnits[1].canCapture = true;
                    kUnits[1].captureRate = UNIT_HP_STEPS;
                    if (withDefender)
                        kUnits.push_back(makeKnownUnit(V592_EN_POS, 1, TANK_MOVE, 1, 1, true, true));
                    const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(V592_W, V592_H, kUnits);

                    PropertyFacts ehq;
                    ehq.buildingIndex = 0;
                    ehq.x = V592_EHQ_POS.x;
                    ehq.y = V592_EHQ_POS.y;
                    ehq.buildingId = QStringLiteral("HQ");
                    ehq.ownerId = 1;
                    ehq.visible = true;
                    ehq.baseIncome = V592_RAW_INC;
                    ehq.incomePerTurn = V592_RAW_INC;
                    ehq.rawIncomePerTurn = V592_RAW_INC;
                    ehq.capturable = true;
                    const std::vector<PropertyFacts> props{ehq};

                    std::vector<CandidateBundle> trCands{makePosBundle(0, V592_TR_POS, V592_TR_POS, V592_THELI_COST, FULL_HP)};
                    AssignmentInput in;
                    in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                    in.unitLinks = {{V592_ID_TR, V592_TR_POS}, {V592_ID_PASS, INVALID_TILE}};
                    if (withDefender)
                        in.unitLinks.push_back({V592_ID_EN, V592_EN_POS});
                    in.actors = {{0, V592_ID_TR, trCands}};
                    TurnPlan tp;
                    const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, V592_ID_TR, trCands[0]));
                    tp.claimDestination(a0, V592_TR_POS);
                    const std::vector<MasterActorSelection> sel{{V592_ID_TR, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
                    const auto built = buildMasterAssignmentProblem(in, {
                        .sessionIdentity = V592_SESS, .selections = sel,
                        .pIncumbentPlan = &tp, .incumbentExecutionOrder = tp.executionOrder().order,
                    });
                    const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                        .width = V592_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                        .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = V592_INF_MOVE,
                        .rowX = 0, .carried = 0, .columns = {},
                    });
                    const ReplyBoard board{.width = V592_W, .height = V592_H, .combat = locPtr};
                    std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                    loc.workLeft = &work;
                    UnifiedTeamEvaluator evaluator(*built.problem, know, field, props, loc, board, 1, work, dummyHq, dummySlots);
                    ReplyPassEvaluation econEval;
                    const std::vector<int> choices{0};
                    (void)evaluator.evaluate(choices, nullptr, &econEval, {}, false);
                    return evaluator.testTransportContinuationValue(econEval);
                };

                const MilliFunds openHqVal = evalHqTransportVal(false);
                const MilliFunds guardedHqVal = evalHqTransportVal(true);
                expect(openHqVal > guardedHqVal && guardedHqVal == 0,
                       "v59_2: armed enemy striker defending enemy HQ interdicts unescorted transport capper drop");
            }

            // v59_3: Delivered capper on neutral city chooses immediate ACTION_CAPTURE over phantom T+1 APC staging.
            {
                constexpr int V593_W = 12;
                constexpr int V593_H = 1;
                constexpr int V593_SESS = 9593;
                constexpr int V593_ID_CAP = 59301;
                constexpr int V593_ID_APC = 59302;
                constexpr int V593_INF_MOVE = 3;
                constexpr int V593_APC_MOVE = 6;
                constexpr int V593_RAW_INC = 1000;
                constexpr MilliFunds V593_APC_COST = 5'000'000;
                constexpr MilliFunds V593_TOWN_INC = 1'000'000;
                constexpr TilePoint V593_CAP_POS{3, 0};
                constexpr TilePoint V593_APC_POS{1, 0};
                constexpr TilePoint V593_FAR_TOWN{9, 0};

                MobilityCostGrid g593(V593_W, V593_H);
                for (int x = 0; x < V593_W; ++x)
                    g593.setTileCost(x, 0, 1);
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = V593_W;
                loc.height = V593_H;
                loc.grids = {g593};
                CombatPawn cap = makePawn(V593_ID_CAP, V593_CAP_POS, V593_INF_MOVE, INF_COST, false);
                cap.capper = true;
                CombatPawn apc = makePawn(V593_ID_APC, V593_APC_POS, V593_APC_MOVE, V593_APC_COST, false);
                apc.transportCapacity = true;
                apc.loadingPlace = 1;
                apc.hasNativeWeapon = false;
                loc.units = {cap, apc};
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [](int, int, int) { return 0.0; };

                KnownUnit kCap = makeKnownUnit(V593_CAP_POS, 0, V593_INF_MOVE, 1, 1, true, true);
                kCap.canCapture = true;
                kCap.captureRate = UNIT_HP_STEPS;
                KnownUnit kApc = makeKnownUnit(V593_APC_POS, 0, V593_APC_MOVE, 0, 0, false, false);
                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(V593_W, V593_H, {kCap, kApc});

                PropertyFacts nearTown;
                nearTown.buildingIndex = 0;
                nearTown.x = V593_CAP_POS.x;
                nearTown.y = 0;
                nearTown.buildingId = QStringLiteral("TOWN");
                nearTown.ownerId = NO_OWNER;
                nearTown.visible = true;
                nearTown.baseIncome = V593_RAW_INC;
                nearTown.incomePerTurn = V593_RAW_INC;
                nearTown.rawIncomePerTurn = V593_RAW_INC;
                nearTown.capturable = true;
                PropertyFacts farTown = nearTown;
                farTown.buildingIndex = 1;
                farTown.x = V593_FAR_TOWN.x;
                const std::vector<PropertyFacts> props{nearTown, farTown};

                CandidateBundle capWait = makePosBundle(0, V593_CAP_POS, V593_CAP_POS, INF_COST, FULL_HP);
                CandidateBundle capAct = makePosBundle(0, V593_CAP_POS, V593_CAP_POS, INF_COST, FULL_HP);
                {
                    CaptureFacts cf;
                    cf.income = {V593_TOWN_INC, 0};
                    cf.ownerBefore = OwnerSign::Neutral;
                    cf.ownerAfter = OwnerSign::Ours;
                    cf.turnsUntilOwned = 1;
                    capAct.bundle.components.push_back(captureComponent(cf));
                }
                std::vector<CandidateBundle> capCands{capWait, capAct};
                std::vector<CandidateBundle> apcCands{
                    makePosBundle(1, V593_APC_POS, V593_APC_POS, V593_APC_COST, FULL_HP),
                    makePosBundle(1, V593_APC_POS, {2, 0}, V593_APC_COST, FULL_HP),
                };
                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{V593_ID_CAP, V593_CAP_POS}, {V593_ID_APC, V593_APC_POS}};
                in.actors = {{0, V593_ID_CAP, capCands}, {1, V593_ID_APC, apcCands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, V593_ID_CAP, capCands[0]));
                tp.claimDestination(a0, V593_CAP_POS);
                const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, V593_ID_APC, apcCands[0]));
                tp.claimDestination(a1, V593_APC_POS);
                const std::vector<MasterActorSelection> sel{
                    {V593_ID_CAP, a0, 0, MasterActorRole::Mutable, 0},
                    {V593_ID_APC, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                };
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = V593_SESS, .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = tp.executionOrder().order,
                });
                const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = V593_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                    .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = V593_INF_MOVE,
                    .rowX = V593_CAP_POS.x, .carried = 0,
                    .columns = {{V593_CAP_POS.x, V593_TOWN_INC, OwnerSign::Neutral}, {V593_FAR_TOWN.x, V593_TOWN_INC, OwnerSign::Neutral}},
                });
                const ReplyBoard board{.width = V593_W, .height = V593_H, .combat = locPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                loc.workLeft = &work;
                const std::vector<int> start{0, 0};
                const std::vector<int> emptyFixed;
                const auto res = optimizeUnifiedTeam(
                    *built.problem, know, field, props, loc, board, start, emptyFixed,
                    1, work, dummyHq, dummySlots, allowAll);
                expect(res.bestScore.valid && res.bestTeam.size() == 2 && res.bestTeam[0] == 1,
                       "v59_3: capper on neutral city chooses immediate ACTION_CAPTURE over phantom T+1 APC staging");
            }

            // v59_4: Own-turn counterfire death vacates screen tile; low-HP Mech prefers ACTION_WAIT screen over lethal fire.
            {
                constexpr int V594_W = 5;
                constexpr int V594_H = 1;
                constexpr int V594_SESS = 9594;
                constexpr int V594_ID_MECH = 59401;
                constexpr int V594_ID_NEO = 59402;
                constexpr int V594_ID_EN = 59403;
                constexpr MilliFunds V594_MECH_COST = 3'000'000;
                constexpr MilliFunds V594_NEO_COST = 22'000'000;
                constexpr MilliFunds V594_MD_COST = 16'000'000;
                constexpr double V594_MECH_HP = 2.0;
                constexpr double V594_MECH_DMG = 10.0;
                constexpr double V594_LETHAL_CTR = 50.0;
                constexpr double V594_MD_VS_NEO = 55.0;
                constexpr double V594_MD_VS_MECH = 75.0;
                constexpr TilePoint V594_NEO_POS{1, 0};
                constexpr TilePoint V594_MECH_POS{2, 0};
                constexpr TilePoint V594_EN_POS{3, 0};

                MobilityCostGrid g594(V594_W, V594_H);
                for (int x = 0; x < V594_W; ++x)
                    g594.setTileCost(x, 0, 1);
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = V594_W;
                loc.height = V594_H;
                loc.grids = {g594};
                CombatPawn mech = makePawn(V594_ID_MECH, V594_MECH_POS, 2, V594_MECH_COST, false, V594_MECH_HP);
                CombatPawn neo = makePawn(V594_ID_NEO, V594_NEO_POS, TANK_MOVE, V594_NEO_COST, false, FULL_HP);
                CombatPawn enMd = makePawn(V594_ID_EN, V594_EN_POS, TANK_MOVE, V594_MD_COST, true, FULL_HP);
                loc.units = {mech, neo, enMd};
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [](int atk, int def, int dist) -> double {
                    if (dist != 1 || atk == def) return 0.0;
                    if (atk == 0 && def == 2) return V594_MECH_DMG;
                    if (atk == 2 && def == 0) return V594_MD_VS_MECH;
                    if (atk == 2 && def == 1) return V594_MD_VS_NEO;
                    return 0.0;
                };
                loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) {
                    return OwnFireReport{.damage = V594_MECH_DMG, .counter = V594_LETHAL_CTR, .weapon = 0, .counterWeapon = 0};
                };

                KnownUnit kMech = makeKnownUnit(V594_MECH_POS, 0, 2, 1, 1, true, true);
                kMech.hpRounded = 2;
                KnownUnit kNeo = makeKnownUnit(V594_NEO_POS, 0, TANK_MOVE, 1, 1, true, true);
                KnownUnit kEn = makeKnownUnit(V594_EN_POS, 1, TANK_MOVE, 1, 1, true, true);
                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(V594_W, V594_H, {kMech, kNeo, kEn});

                CandidateBundle mechWait = makePosBundle(0, V594_MECH_POS, V594_MECH_POS, V594_MECH_COST, V594_MECH_HP);
                CandidateBundle mechFire = makePosBundle(0, V594_MECH_POS, V594_MECH_POS, V594_MECH_COST, V594_MECH_HP);
                {
                    FireFacts ff;
                    ff.targetUnitId = 2;
                    ff.targetTile = V594_EN_POS;
                    ff.targetReplacementCost = V594_MD_COST;
                    ff.targetHpSteps = UNIT_HP_STEPS;
                    ff.targetRealHp = FULL_HP;
                    ff.damageSteps = 1;
                    ff.counterSteps = 2;
                    ff.isolated = OwnFireReport{.damage = V594_MECH_DMG, .counter = V594_LETHAL_CTR, .weapon = 0, .counterWeapon = 0};
                    mechFire.bundle.components.push_back(fireComponent(ff));
                }
                std::vector<CandidateBundle> mechCands{mechWait, mechFire};
                std::vector<CandidateBundle> neoCands{makePosBundle(1, V594_NEO_POS, V594_NEO_POS, V594_NEO_COST, FULL_HP)};

                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{V594_ID_MECH, V594_MECH_POS}, {V594_ID_NEO, V594_NEO_POS}, {V594_ID_EN, V594_EN_POS}};
                in.actors = {{0, V594_ID_MECH, mechCands}, {1, V594_ID_NEO, neoCands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, V594_ID_MECH, mechCands[0]));
                tp.claimDestination(a0, V594_MECH_POS);
                const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, V594_ID_NEO, neoCands[0]));
                tp.claimDestination(a1, V594_NEO_POS);
                const std::vector<MasterActorSelection> sel{
                    {V594_ID_MECH, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                    {V594_ID_NEO, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                };
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = V594_SESS, .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = tp.executionOrder().order,
                });
                const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = V594_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                    .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = 2,
                    .rowX = 0, .carried = 0, .columns = {},
                });
                const ReplyBoard board{.width = V594_W, .height = V594_H, .combat = locPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                loc.workLeft = &work;
                const std::vector<PropertyFacts> noProps;
                const std::vector<int> start{0, 0};
                const std::vector<int> emptyFixed;
                const auto res = optimizeUnifiedTeam(
                    *built.problem, know, field, noProps, loc, board, start, emptyFixed,
                    1, work, dummyHq, dummySlots, allowAll);
                expect(res.bestScore.valid && res.bestTeam.size() == 2 && res.bestTeam[0] == 0,
                       "v59_4: low-HP Mech prefers ACTION_WAIT screen over own-turn counterfire death that exposes Neotank");
            }

            // v59_5: Case B breakthrough retains enemy-factory base-lock occupation alongside non-factory fire breakthrough.
            {
                constexpr int V595_W = 8;
                constexpr int V595_H = 2;
                constexpr int V595_SESS = 9595;
                constexpr int V595_ID_K0 = 59501;
                constexpr int V595_ID_K1 = 59502;
                constexpr int V595_ID_M = 59503;
                constexpr int V595_ID_E1 = 59504;
                constexpr int V595_ID_E2 = 59505;
                constexpr int V595_RAW_INC = 1000;
                constexpr MilliFunds V595_MD_COST = 16'000'000;
                constexpr MilliFunds V595_FAC_DENIAL = 25'000'000;
                constexpr double V595_HALF_DMG = 50.0;
                constexpr double V595_HEAVY_CTR = 60.0;
                constexpr double V595_POKE_DMG = 10.0;
                constexpr TilePoint V595_M_POS{1, 0};
                constexpr TilePoint V595_K0_POS{2, 0};
                constexpr TilePoint V595_EFAC_POS{3, 0};
                constexpr TilePoint V595_K1_POS{3, 1};
                constexpr TilePoint V595_POKE_POS{4, 0};
                constexpr TilePoint V595_E2_POS{5, 0};

                MobilityCostGrid g595(V595_W, V595_H);
                for (int y = 0; y < V595_H; ++y)
                    for (int x = 0; x < V595_W; ++x)
                        g595.setTileCost(x, y, 1);
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = V595_W;
                loc.height = V595_H;
                loc.grids = {g595};
                CombatPawn pK0 = makePawn(V595_ID_K0, V595_K0_POS, TANK_MOVE, V595_MD_COST, false);
                CombatPawn pK1 = makePawn(V595_ID_K1, V595_K1_POS, TANK_MOVE, V595_MD_COST, false);
                CombatPawn pM = makePawn(V595_ID_M, V595_M_POS, TANK_MOVE, TANK_COST, false);
                CombatPawn pE1 = makePawn(V595_ID_E1, V595_EFAC_POS, 1, INF_COST, true);
                CombatPawn pE2 = makePawn(V595_ID_E2, V595_E2_POS, 1, INF_COST, true);
                loc.units = {pK0, pK1, pM, pE1, pE2};
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [](int atk, int def, int dist) -> double {
                    if (dist != 1 || atk == def) return 0.0;
                    if ((atk == 0 || atk == 1) && def == 3) return V595_HALF_DMG;
                    if (atk == 2 && def == 4) return V595_POKE_DMG;
                    return 0.0;
                };
                loc.ownFire = [](int atk, TilePoint, int, double, double, std::array<int, 2>) {
                    if (atk == 2)
                        return OwnFireReport{.damage = V595_POKE_DMG, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                    return OwnFireReport{.damage = V595_HALF_DMG, .counter = V595_HEAVY_CTR, .weapon = 0, .counterWeapon = 0};
                };

                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(V595_W, V595_H, {
                    makeKnownUnit(V595_K0_POS, 0, TANK_MOVE, 1, 1, true, true),
                    makeKnownUnit(V595_K1_POS, 0, TANK_MOVE, 1, 1, true, true),
                    makeKnownUnit(V595_M_POS, 0, TANK_MOVE, 1, 1, true, true),
                    makeKnownUnit(V595_EFAC_POS, 1, 1, 1, 1, true, true),
                    makeKnownUnit(V595_E2_POS, 1, 1, 1, 1, true, true),
                });

                PropertyFacts efac;
                efac.buildingIndex = 0;
                efac.x = V595_EFAC_POS.x;
                efac.y = V595_EFAC_POS.y;
                efac.buildingId = QStringLiteral("FACTORY");
                efac.ownerId = 1;
                efac.visible = true;
                efac.baseIncome = V595_RAW_INC;
                efac.incomePerTurn = V595_RAW_INC;
                efac.rawIncomePerTurn = V595_RAW_INC;
                efac.canProduce = true;
                efac.capturable = true;
                const std::vector<PropertyFacts> props{efac};

                ProductionModelInput pInp;
                pInp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                pInp.width = V595_W;
                pInp.height = V595_H;
                pInp.horizonTurns = DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
                pInp.grids = {g595};
                pInp.enemySiteBlockValue.emplace(std::pair{V595_EFAC_POS.x, V595_EFAC_POS.y}, V595_FAC_DENIAL);
                pInp.sites.push_back(UnifiedProductionSite{
                    .tile = V595_EFAC_POS, .owner = OwnerSign::Enemy,
                    .buildingId = QStringLiteral("FACTORY"), .ownerAvailableFunds = V595_MD_COST});
                UnifiedProductionModel prodModel(pInp);

                const auto makeK = [&](int ki, TilePoint pos) {
                    CandidateBundle w = makePosBundle(ki, pos, pos, V595_MD_COST, FULL_HP);
                    CandidateBundle f = makePosBundle(ki, pos, pos, V595_MD_COST, FULL_HP);
                    FireFacts ff;
                    ff.targetUnitId = 3;
                    ff.targetTile = V595_EFAC_POS;
                    ff.targetReplacementCost = INF_COST;
                    ff.targetHpSteps = UNIT_HP_STEPS;
                    ff.targetRealHp = FULL_HP;
                    ff.damageSteps = UNIT_HP_STEPS / 2;
                    ff.counterSteps = 6;
                    ff.isolated = OwnFireReport{.damage = V595_HALF_DMG, .counter = V595_HEAVY_CTR, .weapon = 0, .counterWeapon = 0};
                    f.bundle.components.push_back(fireComponent(ff));
                    return std::vector<CandidateBundle>{w, f};
                };
                std::vector<CandidateBundle> k0Cands = makeK(0, V595_K0_POS);
                std::vector<CandidateBundle> k1Cands = makeK(1, V595_K1_POS);
                CandidateBundle mWait = makePosBundle(2, V595_M_POS, V595_M_POS, TANK_COST, FULL_HP);
                CandidateBundle mFacLock = makePosBundle(2, V595_M_POS, V595_EFAC_POS, TANK_COST, FULL_HP);
                mFacLock.requiredKilledEnemyIds = {V595_ID_E1};
                mFacLock.requiredKilledKnowledgeIndices = {3};
                CandidateBundle mPokeFire = makePosBundle(2, V595_M_POS, V595_POKE_POS, TANK_COST, FULL_HP);
                {
                    FireFacts ff;
                    ff.targetUnitId = 4;
                    ff.targetTile = V595_E2_POS;
                    ff.targetReplacementCost = INF_COST;
                    ff.targetHpSteps = UNIT_HP_STEPS;
                    ff.targetRealHp = FULL_HP;
                    ff.damageSteps = 1;
                    ff.counterSteps = 0;
                    ff.isolated = OwnFireReport{.damage = V595_POKE_DMG, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                    mPokeFire.bundle.components.push_back(fireComponent(ff));
                    mPokeFire.requiredKilledEnemyIds = {V595_ID_E1};
                    mPokeFire.requiredKilledKnowledgeIndices = {3};
                }
                std::vector<CandidateBundle> mCands{mWait, mFacLock, mPokeFire};

                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {
                    {V595_ID_K0, V595_K0_POS}, {V595_ID_K1, V595_K1_POS},
                    {V595_ID_M, V595_M_POS}, {V595_ID_E1, V595_EFAC_POS}, {V595_ID_E2, V595_E2_POS},
                };
                in.actors = {{0, V595_ID_K0, k0Cands}, {1, V595_ID_K1, k1Cands}, {2, V595_ID_M, mCands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, V595_ID_K0, k0Cands[0]));
                tp.claimDestination(a0, V595_K0_POS);
                const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, V595_ID_K1, k1Cands[0]));
                tp.claimDestination(a1, V595_K1_POS);
                const auto a2 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, V595_ID_M, mCands[0]));
                tp.claimDestination(a2, V595_M_POS);
                const std::vector<MasterActorSelection> sel{
                    {V595_ID_K0, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                    {V595_ID_K1, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                    {V595_ID_M, a2, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                };
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = V595_SESS, .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = tp.executionOrder().order,
                });
                const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = V595_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                    .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = TANK_MOVE,
                    .rowX = 0, .carried = 0, .columns = {},
                });
                const ReplyBoard board{.width = V595_W, .height = V595_H, .combat = locPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                loc.workLeft = &work;
                const std::vector<int> start{0, 0, 0};
                const std::vector<int> emptyFixed;
                const auto res = optimizeUnifiedTeam(
                    *built.problem, know, field, props, loc, board, start, emptyFixed,
                    1, work, dummyHq, dummySlots, allowAll, &prodModel);
                constexpr std::size_t V595_ACTORS = 3;
                expect(res.bestScore.valid && res.bestTeam.size() == V595_ACTORS &&
                           res.bestTeam[0] == 1 && res.bestTeam[1] == 1 && res.bestTeam[2] == 1,
                       "v59_5: Case B retains and selects enemy-factory base-lock occupation over non-factory poke breakthrough");
            }

            // v59_6: Stationary move-or-fire indirect earns positive F0->E0->F1 minimax lookahead credit on mobile enemy in range.
            {
                constexpr int V596_W = 10;
                constexpr int V596_H = 1;
                constexpr int V596_SESS = 9596;
                constexpr int V596_ID_ARTY = 59601;
                constexpr int V596_ID_EN = 59602;
                constexpr int V596_ARTY_MOVE = 5;
                constexpr int V596_ARTY_MIN_R = 2;
                constexpr int V596_ARTY_MAX_R = 3;
                constexpr MilliFunds V596_ARTY_COST = 6'000'000;
                constexpr double V596_SHELL_DMG = 70.0;
                constexpr TilePoint V596_OUT_POS{0, 0};
                constexpr TilePoint V596_IN_POS{1, 0};
                constexpr TilePoint V596_EN_POS{4, 0};

                MobilityCostGrid g596(V596_W, V596_H);
                for (int x = 0; x < V596_W; ++x)
                    g596.setTileCost(x, 0, 1);
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = V596_W;
                loc.height = V596_H;
                loc.grids = {g596};
                CombatPawn arty = makePawn(V596_ID_ARTY, V596_OUT_POS, V596_ARTY_MOVE, V596_ARTY_COST, false);
                CombatPawn enTank = makePawn(V596_ID_EN, V596_EN_POS, TANK_MOVE, TANK_COST, true);
                loc.units = {arty, enTank};
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [](int atk, int def, int dist) -> double {
                    if (atk == 0 && def == 1 && dist >= V596_ARTY_MIN_R && dist <= V596_ARTY_MAX_R)
                        return V596_SHELL_DMG;
                    if (atk == 1 && def == 0 && dist == 1)
                        return V596_SHELL_DMG;
                    return 0.0;
                };

                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(V596_W, V596_H, {
                    makeKnownUnit(V596_OUT_POS, 0, V596_ARTY_MOVE, V596_ARTY_MIN_R, V596_ARTY_MAX_R, true, false),
                    makeKnownUnit(V596_EN_POS, 1, TANK_MOVE, 1, 1, true, true),
                });

                std::vector<CandidateBundle> artyCands{
                    makePosBundle(0, V596_OUT_POS, V596_OUT_POS, V596_ARTY_COST, FULL_HP),
                    makePosBundle(0, V596_OUT_POS, V596_IN_POS, V596_ARTY_COST, FULL_HP),
                };
                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{V596_ID_ARTY, V596_OUT_POS}, {V596_ID_EN, V596_EN_POS}};
                in.actors = {{0, V596_ID_ARTY, artyCands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, V596_ID_ARTY, artyCands[0]));
                tp.claimDestination(a0, V596_OUT_POS);
                const std::vector<MasterActorSelection> sel{{V596_ID_ARTY, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = V596_SESS, .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = tp.executionOrder().order,
                });
                const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = V596_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                    .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = V596_ARTY_MOVE,
                    .rowX = 0, .carried = 0, .columns = {},
                });
                const ReplyBoard board{.width = V596_W, .height = V596_H, .combat = locPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                loc.workLeft = &work;
                const std::vector<PropertyFacts> noProps;
                UnifiedTeamEvaluator evaluator(*built.problem, know, field, noProps, loc, board, 1, work, dummyHq, dummySlots);
                ReplyPassEvaluation evalOut;
                ReplyPassEvaluation evalIn;
                const std::vector<int> chOut{0};
                const std::vector<int> chIn{1};
                (void)evaluator.evaluate(chOut, nullptr, &evalOut, {}, false);
                (void)evaluator.evaluate(chIn, nullptr, &evalIn, {}, false);
                const MilliFunds fwdOut = evaluator.testForwardBoardCoverageValue(evalOut);
                const MilliFunds fwdIn = evaluator.testForwardBoardCoverageValue(evalIn);
                expect(fwdIn > fwdOut && fwdIn > 0,
                       "v59_6: stationary indirect earns positive F0->E0->F1 minimax lookahead credit on mobile enemy in range");
            }
    }
}
