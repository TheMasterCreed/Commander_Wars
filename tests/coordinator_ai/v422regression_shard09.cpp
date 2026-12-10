#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O0,no-var-tracking,no-var-tracking-assignments")
#endif
#include "tests/coordinator_ai/v422regression_common.h"

namespace V422RegressionTests
{
    void runShard09(ExpectFn expect)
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

        // v5.6 Commit 3 regression suite: D2/D3/D5, #417 Load+Fire shelter, #403/#418 vacate+unload,
        // D1 counter-killed cargo, #422 fixed ferry horizon & specialDestruction, #403 capWaitTurns, A1/C1 production.
        {
            // C3-1. D2/D3/D5: 0.1 real-HP floor, lethal cargo collateral, and Crystal exact-owner heal.
            {
                constexpr MilliFunds TEN_K = 10'000'000;
                constexpr MilliFunds SEVEN_K = 7'000'000;
                constexpr MilliFunds FIVE_K = 5'000'000;
                constexpr MilliFunds SIXTEEN_K = 16'000'000;
                constexpr MilliFunds EXPECTED_D2_ONE_HP = 900'000;
                constexpr MilliFunds EXPECTED_D2_FRAC_HP = 2'100'000;
                constexpr MilliFunds EXPECTED_D3_EMPTY = 1'000'000;
                constexpr MilliFunds EXPECTED_D3_LOADED = 8'000'000;
                constexpr MilliFunds EXPECTED_D5_OWN = 3'200'000;
                constexpr std::int32_t SILO_DMG = 3;
                constexpr std::int32_t HP_SIX = 6;
                constexpr std::int32_t HP_EIGHT = 8;
                constexpr double FRAC_HP_51 = 5.1;
                constexpr int MAP_DIM = 8;

                const MilliFunds d2One = specialDamageCapitalDelta(TEN_K, 1, SILO_DMG, false, 1.0);
                const MilliFunds d2Frac = specialDamageCapitalDelta(TEN_K, HP_SIX, SILO_DMG, false, FRAC_HP_51);
                expect(d2One == EXPECTED_D2_ONE_HP && d2Frac == EXPECTED_D2_FRAC_HP,
                       "v56_c3_d2: specialDamageCapitalDelta matches native 0.1 real-HP floor ($900 at 1.0 HP, $2,100 at 5.1 HP)");

                constexpr TilePoint ORIG_TILE{0, 0};
                constexpr TilePoint SILO_TILE{1, 0};
                constexpr TilePoint ENEMY_TILE{5, 5};
                constexpr TilePoint FR_TR_TILE{5, 4};
                const std::vector<SpecialActionUnit> emptySplash{
                    {.tile = ORIG_TILE, .replacementCost = INF_COST, .hpSteps = UNIT_HP_STEPS, .isEnemy = false},
                    {.tile = ENEMY_TILE, .replacementCost = SIXTEEN_K, .hpSteps = UNIT_HP_STEPS, .isEnemy = true},
                    {.tile = FR_TR_TILE, .replacementCost = FIVE_K, .hpSteps = 2, .isEnemy = false, .realHp = 2.0, .loadedCargoCapital = 0},
                };
                const std::vector<SpecialActionUnit> loadedSplash{
                    {.tile = ORIG_TILE, .replacementCost = INF_COST, .hpSteps = UNIT_HP_STEPS, .isEnemy = false},
                    {.tile = ENEMY_TILE, .replacementCost = SIXTEEN_K, .hpSteps = UNIT_HP_STEPS, .isEnemy = true},
                    {.tile = FR_TR_TILE, .replacementCost = FIVE_K, .hpSteps = 2, .isEnemy = false, .realHp = 2.0, .loadedCargoCapital = SEVEN_K},
                };
                const SiloStrikeQuote qEmpty = evaluateBestSiloStrike(
                    MAP_DIM, MAP_DIM, ORIG_TILE, SILO_TILE, INF_COST, UNIT_HP_STEPS, emptySplash, true, SILO_DMG, 1);
                const SiloStrikeQuote qLoaded = evaluateBestSiloStrike(
                    MAP_DIM, MAP_DIM, ORIG_TILE, SILO_TILE, INF_COST, UNIT_HP_STEPS, loadedSplash, true, SILO_DMG, 1);
                expect(qEmpty.friendlyLoss == 0 || qEmpty.netValue > qLoaded.netValue,
                       "v56_c3_d3(a): lethal silo quote penalizes splashing loaded transport");
                const MilliFunds d3EmptyHull = specialDamageCapitalDelta(FIVE_K, 2, SILO_DMG, true, 2.0, 0);
                const MilliFunds d3LoadedHull = specialDamageCapitalDelta(FIVE_K, 2, SILO_DMG, true, 2.0, SEVEN_K);
                expect(d3EmptyHull == EXPECTED_D3_EMPTY && d3LoadedHull == EXPECTED_D3_LOADED,
                       "v56_c3_d3(b): lethal special damage includes loadedCargoCapital ($8,000 vs $1,000 empty)");

                const std::vector<TilePoint> crystalArea{{2, 2}};
                const std::vector<SpecialActionUnit> alliedTeammate{
                    {.tile = {2, 2}, .replacementCost = SIXTEEN_K, .hpSteps = HP_EIGHT, .isEnemy = false, .isExactOwner = false},
                };
                const std::vector<SpecialActionUnit> exactOwnerUnit{
                    {.tile = {2, 2}, .replacementCost = SIXTEEN_K, .hpSteps = HP_EIGHT, .isEnemy = false, .isExactOwner = true},
                };
                const AreaBuildingActionQuote qAlly = evaluateAreaBuildingAction(
                    crystalArea, alliedTeammate, -2, GameEnums::BuildingTarget_Own, false);
                const AreaBuildingActionQuote qOwn = evaluateAreaBuildingAction(
                    crystalArea, exactOwnerUnit, -2, GameEnums::BuildingTarget_Own, false);
                expect(qAlly.netValue == 0 && qOwn.netValue == EXPECTED_D5_OWN,
                       "v56_c3_d5: Crystal area heal credits exact building owner only, never allied teammates");
            }

            // C3-2. #417: Load-and-Sail pairs sheltering ACTION_LOAD passenger with transport's ACTION_FIRE.
            {
                constexpr int LF_W = 6;
                constexpr int LF_H = 5;
                constexpr int SESS_LF = 9568;
                constexpr int ID_CRUISER = 56801;
                constexpr int ID_TCOPTER = 56802;
                constexpr int ID_E_AA = 56803;
                constexpr int ID_E_SUB = 56804;
                constexpr int CRUISER_MOVE = 6;
                constexpr int TCOPTER_MOVE = 6;
                constexpr int AA_MOVE_LF = 6;
                constexpr int UNIT_TYPE_NAVAL = 8;
                constexpr int UNIT_TYPE_AIR_LF = 4;
                constexpr MilliFunds CRUISER_COST = 18'000'000;
                constexpr MilliFunds TCOPTER_COST = 5'000'000;
                constexpr MilliFunds AA_COST_LF = 8'000'000;
                constexpr MilliFunds SUB_COST_LF = 20'000'000;
                constexpr double CRUISER_VS_SUB = 90.0;
                constexpr double AA_VS_TCOPTER = 120.0;
                constexpr int CRUISER_DMG_STEPS = 9;
                constexpr TilePoint CR_START{1, 1};
                constexpr TilePoint CR_FIRE_POS{1, 3};
                constexpr TilePoint TC_START{1, 0};
                constexpr TilePoint TC_ALT{0, 0};
                constexpr TilePoint E_AA_POS{3, 0};
                constexpr TilePoint E_SUB_POS{1, 4};

                MobilityCostGrid seaG(LF_W, LF_H);
                MobilityCostGrid airG(LF_W, LF_H);
                for (int y = 0; y < LF_H; ++y)
                {
                    for (int x = 0; x < LF_W; ++x)
                    {
                        seaG.setTileCost(x, y, 1);
                        airG.setTileCost(x, y, 1);
                    }
                }
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = LF_W;
                loc.height = LF_H;
                loc.grids = {seaG, airG};

                CombatPawn pCr = makePawn(ID_CRUISER, CR_START, CRUISER_MOVE, CRUISER_COST, false);
                pCr.unitType = UNIT_TYPE_NAVAL;
                pCr.grid = 0;
                pCr.travelGrid = 0;
                pCr.transportCapacity = true;
                pCr.loadingPlace = 2;
                pCr.compatiblePassengerKis = {1};
                CombatPawn pTc = makePawn(ID_TCOPTER, TC_START, TCOPTER_MOVE, TCOPTER_COST, false);
                pTc.unitType = UNIT_TYPE_AIR_LF;
                pTc.grid = 1;
                pTc.travelGrid = 1;
                pTc.hasNativeWeapon = false;
                pTc.transportCapacity = true;
                pTc.loadedUnitCount = 1;
                CombatPawn pEaa = makePawn(ID_E_AA, E_AA_POS, AA_MOVE_LF, AA_COST_LF, true);
                CombatPawn pEsub = makePawn(ID_E_SUB, E_SUB_POS, CRUISER_MOVE, SUB_COST_LF, true);
                pEsub.unitType = UNIT_TYPE_NAVAL;
                constexpr int KI_CR_LF = 0;
                constexpr int KI_TC_LF = 1;
                constexpr int KI_EAA_LF = 2;
                constexpr int KI_ESUB_LF = 3;
                loc.units = {pCr, pTc, pEaa, pEsub};
                loc.weapon = [](int a, int b, int) -> double {
                    if (a == KI_CR_LF && b == KI_ESUB_LF) return CRUISER_VS_SUB;
                    if (a == KI_ESUB_LF && b == KI_CR_LF) return CRUISER_VS_SUB;
                    if (a == KI_EAA_LF && b == KI_TC_LF) return AA_VS_TCOPTER;
                    return 0.0;
                };
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.ownFire = [](int a, TilePoint, int b, double aHp, double, std::array<int, 2>) {
                    OwnFireReport rep{};
                    if (a == KI_CR_LF && b == KI_ESUB_LF)
                    {
                        rep.damage = CRUISER_VS_SUB * aHp / FULL_HP;
                        rep.weapon = 0;
                    }
                    return rep;
                };
                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(LF_W, LF_H, {
                    makeKnownUnit(CR_START, 0, CRUISER_MOVE, 1, 1, true, true),
                    makeKnownUnit(TC_START, 0, TCOPTER_MOVE, 0, 0, false, false),
                    makeKnownUnit(E_AA_POS, 1, AA_MOVE_LF, 1, 1, true, true),
                    makeKnownUnit(E_SUB_POS, 1, CRUISER_MOVE, 1, 1, true, true),
                });
                CandidateBundle crFire = makePosBundle(KI_CR_LF, CR_START, CR_FIRE_POS, CRUISER_COST, FULL_HP);
                {
                    FireFacts ff;
                    ff.targetUnitId = KI_ESUB_LF;
                    ff.targetTile = E_SUB_POS;
                    ff.targetReplacementCost = SUB_COST_LF;
                    ff.targetHpSteps = UNIT_HP_STEPS;
                    ff.targetRealHp = FULL_HP;
                    ff.damageSteps = CRUISER_DMG_STEPS;
                    ff.counterSteps = 0;
                    ff.isolated = OwnFireReport{.damage = CRUISER_VS_SUB, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                    crFire.bundle.components.push_back(fireComponent(ff));
                }
                std::vector<CandidateBundle> crCands{
                    makePosBundle(0, CR_START, CR_START, CRUISER_COST, FULL_HP),
                    crFire,
                };
                CandidateBundle tcLoad = makePosBundle(1, TC_START, CR_START, TCOPTER_COST, FULL_HP);
                {
                    ServiceFacts sf;
                    sf.partnerUnitId = 0;
                    sf.serviceKind = ServiceActionKind::Load;
                    sf.transportSlotsAvailable = 2;
                    tcLoad.bundle.components.push_back(serviceComponent(sf));
                }
                std::vector<CandidateBundle> tcCands{
                    makePosBundle(1, TC_START, TC_START, TCOPTER_COST, FULL_HP),
                    makePosBundle(1, TC_START, TC_ALT, TCOPTER_COST, FULL_HP),
                    tcLoad,
                };
                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{ID_CRUISER, CR_START}, {ID_TCOPTER, TC_START}, {ID_E_AA, E_AA_POS}, {ID_E_SUB, E_SUB_POS}};
                in.actors = {{0, ID_CRUISER, crCands}, {1, ID_TCOPTER, tcCands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_CRUISER, crCands[0]));
                tp.claimDestination(a0, CR_START);
                const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_TCOPTER, tcCands[0]));
                tp.claimDestination(a1, TC_START);
                const std::vector<MasterActorSelection> sel{
                    {ID_CRUISER, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                    {ID_TCOPTER, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                };
                const auto ord = tp.executionOrder().order;
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = SESS_LF, .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                });
                expect(built.problem.has_value(), "v56_c3_load_fire_shelter(a): Cruiser + T-Copter problem builds");
                if (built.problem)
                {
                    const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                        .width = LF_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                        .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                        .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                    });
                    const ReplyBoard board{.width = LF_W, .height = LF_H, .combat = locPtr};
                    std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                    loc.workLeft = &work;
                    const std::vector<int> start{0, 0};
                    const std::vector<int> emptyFixed;
                    const auto res = optimizeUnifiedTeam(
                        *built.problem, know, field, {}, loc, board, start, emptyFixed,
                        1, work, dummyHq, dummySlots, allowAll);
                    expect(res.bestScore.valid && res.bestTeam.size() == 2 &&
                               res.bestTeam[0] == 1 && res.bestTeam[1] == 2,
                           "v56_c3_load_fire_shelter(b) (#417): Cruiser keeps ACTION_FIRE while sheltering threatened T-Copter via ACTION_LOAD");
                }
            }

            // C3-3. D1: counter-killed carrier loses loaded cargo capital in fire ledger.
            {
                constexpr int D1_W = 5;
                constexpr int D1_H = 3;
                constexpr int SESS_D1 = 9569;
                constexpr int ID_OWN_CR = 56901;
                constexpr int ID_EN_CR = 56902;
                constexpr int CR_MOVE_D1 = 6;
                constexpr MilliFunds CR_COST_D1 = 18'000'000;
                constexpr MilliFunds CARGO_COST_D1 = 10'000'000;
                constexpr double CR_VS_CR = 55.0;
                constexpr TilePoint OWN_POS{1, 1};
                constexpr TilePoint EN_POS{2, 1};

                MobilityCostGrid d1G(D1_W, D1_H);
                for (int y = 0; y < D1_H; ++y)
                    for (int x = 0; x < D1_W; ++x)
                        d1G.setTileCost(x, y, 1);

                const auto evalCruiserShot = [&](MilliFunds cargoCapital) -> MilliFunds {
                    auto locPtr = std::make_shared<CombatTerrain>();
                    CombatTerrain & loc = *locPtr;
                    loc.width = D1_W;
                    loc.height = D1_H;
                    loc.grids = {d1G};
                    CombatPawn pOwn = makePawn(ID_OWN_CR, OWN_POS, CR_MOVE_D1, CR_COST_D1, false);
                    pOwn.realHp = 1.0;
                    pOwn.loadedUnitCount = cargoCapital > 0 ? 1 : 0;
                    pOwn.loadedCargoCost = cargoCapital;
                    CombatPawn pEn = makePawn(ID_EN_CR, EN_POS, CR_MOVE_D1, CR_COST_D1, true);
                    loc.units = {pOwn, pEn};
                    constexpr double CR_SELF_DMG_D1 = 5.0;
                    constexpr double CR_LETHAL_CTR_D1 = 50.0;
                    loc.weapon = [](int, int, int) -> double { return CR_VS_CR; };
                    loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                    loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) {
                        return OwnFireReport{.damage = CR_SELF_DMG_D1, .counter = CR_LETHAL_CTR_D1, .weapon = 0, .counterWeapon = 0};
                    };
                    KnownUnit kOwn = makeKnownUnit(OWN_POS, 0, CR_MOVE_D1, 1, 1, true, true);
                    kOwn.hpRounded = 1;
                    KnownUnit kEn = makeKnownUnit(EN_POS, 1, CR_MOVE_D1, 1, 1, true, true);
                    const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(D1_W, D1_H, {kOwn, kEn});
                    CandidateBundle waitC = makePosBundle(0, OWN_POS, OWN_POS, CR_COST_D1, 1.0);
                    CandidateBundle fireC = makePosBundle(0, OWN_POS, OWN_POS, CR_COST_D1, 1.0);
                    {
                        FireFacts ff;
                        ff.targetUnitId = 1;
                        ff.targetTile = EN_POS;
                        ff.targetReplacementCost = CR_COST_D1;
                        ff.targetHpSteps = UNIT_HP_STEPS;
                        ff.targetRealHp = FULL_HP;
                        ff.damageSteps = 1;
                        ff.counterSteps = 1;
                        ff.isolated = OwnFireReport{.damage = CR_SELF_DMG_D1, .counter = CR_LETHAL_CTR_D1, .weapon = 0, .counterWeapon = 0};
                        fireC.bundle.components.push_back(fireComponent(ff));
                    }
                    std::vector<CandidateBundle> cands{waitC, fireC};
                    AssignmentInput in;
                    in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                    in.unitLinks = {{ID_OWN_CR, OWN_POS}, {ID_EN_CR, EN_POS}};
                    in.actors = {{0, ID_OWN_CR, cands}};
                    TurnPlan tp;
                    const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_OWN_CR, cands[0]));
                    tp.claimDestination(a0, OWN_POS);
                    const std::vector<MasterActorSelection> sel{{ID_OWN_CR, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
                    const auto ord = tp.executionOrder().order;
                    const auto built = buildMasterAssignmentProblem(in, {
                        .sessionIdentity = SESS_D1, .selections = sel,
                        .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                    });
                    const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                        .width = D1_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                        .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                        .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                    });
                    const ReplyBoard board{.width = D1_W, .height = D1_H, .combat = locPtr};
                    std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                    loc.workLeft = &work;
                    UnifiedTeamEvaluator eval(*built.problem, know, field, {}, loc, board, 1, work, dummyHq, dummySlots);
                    return eval.evaluate(std::array<int, 1>{1}).realizedMaterial;
                };
                const MilliFunds matEmpty = evalCruiserShot(0);
                const MilliFunds matLoaded = evalCruiserShot(CARGO_COST_D1);
                expect(matEmpty - matLoaded == CARGO_COST_D1,
                       "v56_c3_d1: counter-killed carrier loses exact loadedCargoCost ($10,000) in realizedMaterial");
            }

            // C3-4. #422: CombatTerrain::specialDestruction enforces lethal 0 HP vs 1 HP floor on building weapons.
            {
                constexpr int BW_W = 5;
                constexpr int BW_H = 3;
                constexpr int SESS_BW = 9570;
                constexpr int ID_TANK_BW = 57001;
                constexpr int TANK_MOVE_BW = 6;
                constexpr int CANNON_DMG_BW = 3;
                constexpr MilliFunds TANK_COST_BW = 7'000'000;
                constexpr TilePoint TANK_POS_BW{2, 1};
                constexpr TilePoint CANNON_POS_BW{2, 2};

                MobilityCostGrid bwG(BW_W, BW_H);
                for (int y = 0; y < BW_H; ++y)
                    for (int x = 0; x < BW_W; ++x)
                        bwG.setTileCost(x, y, 1);

                const auto evalCannonHazard = [&](bool specDestruct) -> MilliFunds {
                    auto locPtr = std::make_shared<CombatTerrain>();
                    CombatTerrain & loc = *locPtr;
                    loc.width = BW_W;
                    loc.height = BW_H;
                    loc.grids = {bwG};
                    loc.specialDestruction = specDestruct;
                    CombatPawn pT = makePawn(ID_TANK_BW, TANK_POS_BW, TANK_MOVE_BW, TANK_COST_BW, false);
                    pT.realHp = 2.0;
                    loc.units = {pT};
                    loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                    loc.weapon = [](int, int, int) -> double { return 0.0; };
                    loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };
                    BreakableTerrainTile cannon;
                    cannon.tile = CANNON_POS_BW;
                    cannon.hpSteps = UNIT_HP_STEPS;
                    cannon.hazardActiveE0 = true;
                    cannon.hazardDamageSteps = CANNON_DMG_BW;
                    cannon.hazardSingleTarget = true;
                    cannon.hazardTiles = {TANK_POS_BW};
                    loc.breakableTerrains.push_back(cannon);
                    KnownUnit kT = makeKnownUnit(TANK_POS_BW, 0, TANK_MOVE_BW, 1, 1, true, true);
                    kT.hpRounded = 2;
                    const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(BW_W, BW_H, {kT});
                    std::vector<CandidateBundle> cands{makePosBundle(0, TANK_POS_BW, TANK_POS_BW, TANK_COST_BW, 2.0)};
                    AssignmentInput in;
                    in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                    in.unitLinks = {{ID_TANK_BW, TANK_POS_BW}};
                    in.actors = {{0, ID_TANK_BW, cands}};
                    TurnPlan tp;
                    const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_TANK_BW, cands[0]));
                    tp.claimDestination(a0, TANK_POS_BW);
                    const std::vector<MasterActorSelection> sel{{ID_TANK_BW, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
                    const auto ord = tp.executionOrder().order;
                    const auto built = buildMasterAssignmentProblem(in, {
                        .sessionIdentity = SESS_BW, .selections = sel,
                        .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                    });
                    const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                        .width = BW_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                        .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                        .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                    });
                    const ReplyBoard board{.width = BW_W, .height = BW_H, .combat = locPtr};
                    std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                    loc.workLeft = &work;
                    UnifiedTeamEvaluator eval(*built.problem, know, field, {}, loc, board, 1, work, dummyHq, dummySlots);
                    return eval.evaluate(std::array<int, 1>{0}).worstEconomicValue;
                };
                const MilliFunds nonLethalMat = evalCannonHazard(false);
                const MilliFunds lethalMat = evalCannonHazard(true);
                expect(lethalMat < nonLethalMat,
                       "v56_c3_special_destruction: 2-HP unit under 3-dmg Black Cannon loses strictly more capital when specialDestruction=true");
            }

            // C3-5. #422: CombatTerrain::maxFerryHorizon caps ferry valuation at explicit fixed H=4.
            {
                constexpr int FH_W = 14;
                constexpr int FH_H = 3;
                constexpr int SESS_FH = 9571;
                constexpr int ID_HELI_FH = 57101;
                constexpr int ID_INF_FH = 57102;
                constexpr int HELI_MOVE_FH = 3;
                constexpr int FIXED_H_FOUR = 4;
                constexpr int UNIT_TYPE_AIR_FH = 4;
                constexpr int UNIT_TYPE_INF_FH = 1;
                constexpr int RAW_TOWN_INC_FH = 1000;
                constexpr MilliFunds HELI_COST_FH = 5'000'000;
                constexpr TilePoint HELI_START_FH{1, 1};
                constexpr TilePoint HELI_STEP_FH{4, 1};
                constexpr TilePoint FAR_CITY_FH{12, 1};

                constexpr int FAR_ISLAND_MIN_X = 11;
                MobilityCostGrid airG(FH_W, FH_H);
                MobilityCostGrid footG(FH_W, FH_H);
                for (int y = 0; y < FH_H; ++y)
                {
                    for (int x = 0; x < FH_W; ++x)
                    {
                        airG.setTileCost(x, y, 1);
                        footG.setTileCost(x, y, (x <= 1 || x >= FAR_ISLAND_MIN_X) ? 1 : IMPASSABLE_COST);
                    }
                }
                const auto evalFerryWithCap = [&](int ferryCap) -> MilliFunds {
                    auto locPtr = std::make_shared<CombatTerrain>();
                    CombatTerrain & loc = *locPtr;
                    loc.width = FH_W;
                    loc.height = FH_H;
                    loc.grids = {footG, airG};
                    loc.maxFerryHorizon = ferryCap;
                    CombatPawn pHeli = makePawn(ID_HELI_FH, HELI_START_FH, HELI_MOVE_FH, HELI_COST_FH, false);
                    pHeli.unitType = UNIT_TYPE_AIR_FH;
                    pHeli.grid = 1;
                    pHeli.travelGrid = 1;
                    pHeli.hasNativeWeapon = false;
                    pHeli.loadingPlace = 1;
                    pHeli.loadedUnitCount = 1;
                    pHeli.transportCapacity = true;
                    pHeli.loadedCargoKis = {1};
                    pHeli.loadedCargoCost = INF_COST;
                    CombatPawn pInf = makePawn(ID_INF_FH, HELI_START_FH, CAP_MOVE, INF_COST, false);
                    pInf.present = false;
                    pInf.capper = true;
                    pInf.unitType = UNIT_TYPE_INF_FH;
                    pInf.grid = 0;
                    pInf.carrierKnowledgeIndex = 0;
                    pInf.cargoSlotIndex = 0;
                    loc.units = {pHeli, pInf};
                    loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                    loc.weapon = [](int, int, int) -> double { return 0.0; };
                    loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };
                    KnownUnit kHeli = makeKnownUnit(HELI_START_FH, 0, HELI_MOVE_FH, 0, 0, false, false);
                    KnownUnit kInf = makeKnownUnit(HELI_START_FH, 0, CAP_MOVE, 1, 1, true, true);
                    kInf.carrier = 0;
                    kInf.canCapture = true;
                    kInf.captureRate = UNIT_HP_STEPS;
                    const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(FH_W, FH_H, {kHeli, kInf});
                    PropertyFacts farProp;
                    farProp.buildingIndex = 0;
                    farProp.x = FAR_CITY_FH.x;
                    farProp.y = FAR_CITY_FH.y;
                    farProp.buildingId = QStringLiteral("TOWN");
                    farProp.ownerId = NO_OWNER;
                    farProp.visible = true;
                    farProp.baseIncome = RAW_TOWN_INC_FH;
                    farProp.incomePerTurn = RAW_TOWN_INC_FH;
                    farProp.rawIncomePerTurn = RAW_TOWN_INC_FH;
                    farProp.capturable = true;
                    const std::vector<PropertyFacts> props{farProp};
                    std::vector<CandidateBundle> cands{
                        makePosBundle(0, HELI_START_FH, HELI_START_FH, HELI_COST_FH, FULL_HP),
                        makePosBundle(0, HELI_START_FH, HELI_STEP_FH, HELI_COST_FH, FULL_HP),
                    };
                    AssignmentInput in;
                    in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                    in.unitLinks = {{ID_HELI_FH, HELI_START_FH}, {NO_UNIT, INVALID_TILE}};
                    in.actors = {{0, ID_HELI_FH, cands}};
                    TurnPlan tp;
                    const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_HELI_FH, cands[0]));
                    tp.claimDestination(a0, HELI_START_FH);
                    const std::vector<MasterActorSelection> sel{{ID_HELI_FH, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
                    const auto ord = tp.executionOrder().order;
                    const auto built = buildMasterAssignmentProblem(in, {
                        .sessionIdentity = SESS_FH, .selections = sel,
                        .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                    });
                    const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                        .width = FH_W, .horizon = FIXED_H_FOUR,
                        .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                        .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                    });
                    const ReplyBoard board{.width = FH_W, .height = FH_H, .combat = locPtr};
                    std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                    loc.workLeft = &work;
                    UnifiedTeamEvaluator eval(*built.problem, know, field, props, loc, board, 1, work, dummyHq, dummySlots);
                    return eval.evaluate(std::array<int, 1>{1}).transportValue;
                };
                const MilliFunds tvFixed4 = evalFerryWithCap(FIXED_H_FOUR);
                const MilliFunds tvAuto = evalFerryWithCap(0);
                expect(tvFixed4 == 0 && tvAuto > 0,
                       "v56_c3_fixed_ferry_horizon: explicit maxFerryHorizon=4 pays 0 for turn-5 island capture while auto pays > 0");
            }

            // C3-6. Production A1 (stepped per-turn terrain ETA) and C1 (owner-specific enemyLostIncome capture swing).
            {
                constexpr int PA_W = 6;
                constexpr int PA_H = 2;
                constexpr int HORIZON_THREE = 3;
                constexpr int HORIZON_TEN = 10;
                constexpr int INF_MOVE_PA = 3;
                constexpr MilliFunds ONE_K = 1'000'000;
                constexpr MilliFunds TWO_K = 2'000'000;
                constexpr MilliFunds TEN_K_FUNDS = 10'000'000;
                constexpr double INF_VS_INF_PA = 55.0;
                constexpr TilePoint FAC_PA{0, 0};
                constexpr TilePoint ENEMY_PA{4, 0};
                constexpr TilePoint PROP_PA{2, 0};

                constexpr int MTN_END_X = 3;
                const auto evalTerrainRoute = [&](int midCost) -> MilliFunds {
                    MobilityCostGrid g(PA_W, PA_H);
                    for (int y = 0; y < PA_H; ++y)
                        for (int x = 0; x < PA_W; ++x)
                            g.setTileCost(x, y, (x >= 1 && x <= MTN_END_X) ? midCost : 1);
                    ProductionModelInput inp;
                    inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                    inp.width = PA_W;
                    inp.height = PA_H;
                    inp.horizonTurns = HORIZON_THREE;
                    inp.currentFunds = TEN_K_FUNDS;
                    inp.nextTurnIncome = TEN_K_FUNDS;
                    inp.totalFriendlyCombatCapital = TEN_K_FUNDS;
                    inp.grids = {g};
                    ProductionEnemyUnit e;
                    e.knowledgeUnitIndex = 0;
                    e.tile = ENEMY_PA;
                    e.gridId = 0;
                    e.replacementCost = INF_COST;
                    e.hp = FULL_HP;
                    e.movementPoints = INF_MOVE_PA;
                    e.canMoveAndFire = true;
                    inp.enemies.push_back(e);
                    ProductionUnitTemplate tmpl;
                    tmpl.unitId = QStringLiteral("INFANTRY");
                    tmpl.cost = INF_COST;
                    tmpl.movementPoints = INF_MOVE_PA;
                    tmpl.minRange = 1;
                    tmpl.maxRange = 1;
                    tmpl.canMoveAndFire = true;
                    tmpl.hasWeapons = true;
                    tmpl.canCapture = true;
                    tmpl.gridId = 0;
                    tmpl.baseDamageVsEnemy = {INF_VS_INF_PA};
                    tmpl.returnDamageFromEnemy = {0.0};
                    tmpl.enemyFirstStrikeVsMe = {0.0};
                    tmpl.counterDamageWhenStruck = {0.0};
                    inp.templates.push_back(tmpl);
                    UnifiedProductionSite site;
                    site.tile = FAC_PA;
                    site.owner = OwnerSign::Ours;
                    site.buildingId = QStringLiteral("FACTORY");
                    site.buildableTemplateIndices = {0};
                    inp.sites.push_back(site);
                    UnifiedProductionModel model(std::move(inp));
                    const std::array<TilePoint, 1> openFac{FAC_PA};
                    const ProductionPlan plan = model.planBuilds(openFac, TEN_K_FUNDS);
                    return plan.orders.empty() ? 0 : plan.orders.front().combatGain;
                };
                const MilliFunds combatFlat = evalTerrainRoute(1);
                const MilliFunds combatMountains = evalTerrainRoute(2);
                expect(combatFlat > combatMountains,
                       "v56_c3_prod_a1: stepped per-turn ETA charges 3 activations across three 2-cost mountains vs 1 on plains");

                const auto evalEnemyPropCapture = [&](MilliFunds enemyLost) -> MilliFunds {
                    MobilityCostGrid g(PA_W, PA_H);
                    for (int y = 0; y < PA_H; ++y)
                        for (int x = 0; x < PA_W; ++x)
                            g.setTileCost(x, y, 1);
                    ProductionModelInput inp;
                    inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                    inp.width = PA_W;
                    inp.height = PA_H;
                    inp.horizonTurns = HORIZON_TEN;
                    inp.currentFunds = TEN_K_FUNDS;
                    inp.nextTurnIncome = TEN_K_FUNDS;
                    inp.totalFriendlyCombatCapital = TEN_K_FUNDS;
                    inp.grids = {g};
                    ProductionCapturableProperty prop;
                    prop.tile = PROP_PA;
                    prop.owner = OwnerSign::Enemy;
                    prop.income = ONE_K;
                    prop.enemyLostIncome = enemyLost;
                    inp.properties.push_back(prop);
                    ProductionUnitTemplate tmpl;
                    tmpl.unitId = QStringLiteral("INFANTRY");
                    tmpl.cost = INF_COST;
                    tmpl.movementPoints = INF_MOVE_PA;
                    tmpl.minRange = 1;
                    tmpl.maxRange = 1;
                    tmpl.canMoveAndFire = true;
                    tmpl.canCapture = true;
                    tmpl.captureRate = UNIT_HP_STEPS;
                    tmpl.gridId = 0;
                    inp.templates.push_back(tmpl);
                    UnifiedProductionSite site;
                    site.tile = FAC_PA;
                    site.owner = OwnerSign::Ours;
                    site.buildingId = QStringLiteral("FACTORY");
                    site.buildableTemplateIndices = {0};
                    inp.sites.push_back(site);
                    UnifiedProductionModel model(std::move(inp));
                    const std::array<TilePoint, 1> openFac{FAC_PA};
                    const ProductionPlan plan = model.planBuilds(openFac, TEN_K_FUNDS);
                    return plan.orders.empty() ? 0 : plan.orders.front().capperGain;
                };
                const MilliFunds capOneOne = evalEnemyPropCapture(ONE_K);
                const MilliFunds capOneTwo = evalEnemyPropCapture(TWO_K);
                expect(capOneTwo > capOneOne && capOneTwo < capOneOne * 2,
                       "v56_c3_prod_c1: capturing enemy double-income town uses oldOwnerIncome + newOwnerIncome ($3k swing, not doubled $4k)");
            }
        }
    }
}
