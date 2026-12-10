#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O0,no-var-tracking,no-var-tracking-assignments")
#endif
#include "tests/coordinator_ai/v422regression_common.h"

namespace V422RegressionTests
{
    void runShard10(ExpectFn expect)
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

            // #17: Crystal healing starts from rounded HP (5.1 + 2 -> 8.0 = $2,900 on $10k hull).
            {
                constexpr MilliFunds TEN_K_C17 = 10'000'000;
                constexpr MilliFunds EXPECTED_CRYSTAL_51 = 2'900'000;
                constexpr std::int32_t HP_STEPS_SIX = 6;
                constexpr double REAL_HP_51 = 5.1;
                const std::vector<TilePoint> area{{2, 2}};
                const std::vector<SpecialActionUnit> unit51{
                    {.tile = {2, 2}, .replacementCost = TEN_K_C17, .hpSteps = HP_STEPS_SIX,
                     .isEnemy = false, .realHp = REAL_HP_51, .isExactOwner = true},
                };
                const AreaBuildingActionQuote q51 = evaluateAreaBuildingAction(
                    area, unit51, -2, GameEnums::BuildingTarget_Own, false);
                expect(q51.netValue == EXPECTED_CRYSTAL_51,
                       "v57_c4_17: Crystal +2 heal on 5.1-HP $10k unit reaches 8.0 HP ($2,900 gain, not $2,000)");
            }

            // #1: Tactical ferry uses actual passenger effective MP (4-MP reaches 4-cost island walk in 1 turn vs 2 for 3-MP)
            // and actual capture rate (5-HP capper needs 4 capture actions vs 2 for 10-HP capper).
            {
                constexpr int F1_W = 10;
                constexpr int F1_H = 3;
                constexpr int SESS_F1 = 9572;
                constexpr int ID_HELI_F1 = 57201;
                constexpr int ID_INF_F1 = 57202;
                constexpr int HELI_MOVE_F1 = 6;
                constexpr int CAP_MOVE_THREE = 3;
                constexpr int CAP_MOVE_FOUR = 4;
                constexpr int CAP_HP_FIVE = 5;
                constexpr int UNIT_TYPE_AIR_F1 = 4;
                constexpr int UNIT_TYPE_INF_F1 = 1;
                constexpr int RAW_TOWN_INC_F1 = 1000;
                constexpr int ISLAND_START_X = 4;
                constexpr MilliFunds HELI_COST_F1 = 5'000'000;
                constexpr TilePoint HELI_START_F1{1, 1};
                constexpr TilePoint HELI_DROP_ADJ_F1{4, 1};
                constexpr TilePoint ISLAND_CITY_F1{9, 1};

                MobilityCostGrid airG(F1_W, F1_H);
                MobilityCostGrid footG(F1_W, F1_H);
                for (int y = 0; y < F1_H; ++y)
                {
                    for (int x = 0; x < F1_W; ++x)
                    {
                        airG.setTileCost(x, y, (x <= ISLAND_START_X) ? 1 : IMPASSABLE_COST);
                        footG.setTileCost(x, y, (x <= 1 || x >= ISLAND_START_X) ? 1 : IMPASSABLE_COST);
                    }
                }
                const auto evalFerryPassenger = [&](int passMove, int passHp) -> MilliFunds {
                    auto locPtr = std::make_shared<CombatTerrain>();
                    CombatTerrain & loc = *locPtr;
                    loc.width = F1_W;
                    loc.height = F1_H;
                    loc.grids = {footG, airG};
                    CombatPawn pHeli = makePawn(ID_HELI_F1, HELI_START_F1, HELI_MOVE_F1, HELI_COST_F1, false);
                    pHeli.unitType = UNIT_TYPE_AIR_F1;
                    pHeli.grid = 1;
                    pHeli.travelGrid = 1;
                    pHeli.hasNativeWeapon = false;
                    pHeli.loadingPlace = 1;
                    pHeli.loadedUnitCount = 1;
                    pHeli.transportCapacity = true;
                    pHeli.loadedCargoKis = {1};
                    pHeli.loadedCargoCost = INF_COST;
                    CombatPawn pInf = makePawn(ID_INF_F1, HELI_START_F1, passMove, INF_COST, false);
                    pInf.present = false;
                    pInf.capper = true;
                    pInf.realHp = static_cast<double>(passHp);
                    pInf.unitType = UNIT_TYPE_INF_F1;
                    pInf.grid = 0;
                    pInf.carrierKnowledgeIndex = 0;
                    pInf.cargoSlotIndex = 0;
                    loc.units = {pHeli, pInf};
                    loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                    loc.weapon = [](int, int, int) -> double { return 0.0; };
                    loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };
                    KnownUnit kHeli = makeKnownUnit(HELI_START_F1, 0, HELI_MOVE_F1, 0, 0, false, false);
                    KnownUnit kInf = makeKnownUnit(HELI_START_F1, 0, passMove, 1, 1, true, true);
                    kInf.carrier = 0;
                    kInf.hpRounded = passHp;
                    kInf.canCapture = true;
                    kInf.captureRate = passHp;
                    const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(F1_W, F1_H, {kHeli, kInf});
                    PropertyFacts prop;
                    prop.buildingIndex = 0;
                    prop.x = ISLAND_CITY_F1.x;
                    prop.y = ISLAND_CITY_F1.y;
                    prop.buildingId = QStringLiteral("TOWN");
                    prop.ownerId = NO_OWNER;
                    prop.visible = true;
                    prop.baseIncome = RAW_TOWN_INC_F1;
                    prop.incomePerTurn = RAW_TOWN_INC_F1;
                    prop.rawIncomePerTurn = RAW_TOWN_INC_F1;
                    prop.capturable = true;
                    const std::vector<PropertyFacts> props{prop};
                    std::vector<CandidateBundle> cands{
                        makePosBundle(0, HELI_START_F1, HELI_START_F1, HELI_COST_F1, FULL_HP),
                        makePosBundle(0, HELI_START_F1, HELI_DROP_ADJ_F1, HELI_COST_F1, FULL_HP),
                    };
                    AssignmentInput in;
                    in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                    in.unitLinks = {{ID_HELI_F1, HELI_START_F1}, {NO_UNIT, INVALID_TILE}};
                    in.actors = {{0, ID_HELI_F1, cands}};
                    TurnPlan tp;
                    const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_HELI_F1, cands[0]));
                    tp.claimDestination(a0, HELI_START_F1);
                    const std::vector<MasterActorSelection> sel{{ID_HELI_F1, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
                    const auto ord = tp.executionOrder().order;
                    const auto built = buildMasterAssignmentProblem(in, {
                        .sessionIdentity = SESS_F1, .selections = sel,
                        .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                    });
                    const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                        .width = F1_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                        .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE_THREE,
                        .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                    });
                    const ReplyBoard board{.width = F1_W, .height = F1_H, .combat = locPtr};
                    std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                    loc.workLeft = &work;
                    UnifiedTeamEvaluator eval(*built.problem, know, field, props, loc, board, 1, work, dummyHq, dummySlots);
                    return eval.evaluate(std::array<int, 1>{1}).transportValue;
                };
                const MilliFunds tv3MpFull = evalFerryPassenger(CAP_MOVE_THREE, UNIT_HP_STEPS);
                const MilliFunds tv4MpFull = evalFerryPassenger(CAP_MOVE_FOUR, UNIT_HP_STEPS);
                const MilliFunds tv3MpHalf = evalFerryPassenger(CAP_MOVE_THREE, CAP_HP_FIVE);
                expect(tv4MpFull > tv3MpFull && tv3MpFull > tv3MpHalf,
                       "v57_c4_1: tactical ferry uses actual passenger MP (4-MP > 3-MP on 4-cost island walk) and actual HP capture rate (10-HP > 5-HP)");
            }

            // #5: AW4 terrain defense formula (100 / (100 + def)) vs AW1-3 subtractive (0.70 at 3 stars).
            {
                constexpr std::int32_t THREE_STARS = 3;
                constexpr double DEF_PER_STAR_TEN = 10.0;
                constexpr double AW3_EXPECTED = 0.70;
                constexpr double AW4_EXPECTED = 100.0 / 130.0;
                constexpr double FACTOR_EPS = 1e-6;
                ProductionEnemyUnit e;
                e.defenseStars = THREE_STARS;
                const double fAw3 = UnifiedProductionModel::defenderTerrainFactor(
                    e, FULL_HP, false, DEF_PER_STAR_TEN, true);
                const double fAw4 = UnifiedProductionModel::defenderTerrainFactor(
                    e, FULL_HP, true, DEF_PER_STAR_TEN, true);
                expect(std::abs(fAw3 - AW3_EXPECTED) < FACTOR_EPS &&
                           std::abs(fAw4 - AW4_EXPECTED) < FACTOR_EPS &&
                           fAw4 > fAw3,
                       "v57_c4_5: AW4 3-star terrain defense yields 100/130 (~0.769) vs AW1-3 0.70");
            }

            // #9: Post-damage capture rate scales proportionally with remaining HP (Sami 15 CP at 10 HP -> 9 CP at 6 HP).
            {
                constexpr std::int32_t SAMI_FULL_RATE = 15;
                constexpr std::int32_t LOST_FOUR_STEPS = 4;
                constexpr std::int32_t EXPECTED_SAMI_SIX_HP = 9;
                constexpr std::int32_t EXPECTED_STD_SIX_HP = 6;
                const std::int32_t samiAfter = replyCaptureRate(SAMI_FULL_RATE, LOST_FOUR_STEPS, false, UNIT_HP_STEPS);
                const std::int32_t stdAfter = replyCaptureRate(UNIT_HP_STEPS, LOST_FOUR_STEPS, false, UNIT_HP_STEPS);
                expect(samiAfter == EXPECTED_SAMI_SIX_HP && stdAfter == EXPECTED_STD_SIX_HP,
                       "v57_c4_9: replyCaptureRate scales proportionally (Sami 15 -> 9 CP at 6 HP, standard 10 -> 6 CP)");
            }

            // #7 & #8 & #11 & #12: Production live empty-gun pad threat, Cruiser dual magazines,
            // Depot 0-HP vs Rachel 3-HP enemy repair, and post-power Wave-1+ futureCost.
            {
                constexpr int P4_W = 8;
                constexpr int P4_H = 3;
                constexpr int HORIZON_P4 = 10;
                constexpr int CRUISER_MOVE_P4 = 6;
                constexpr int TANK_MOVE_P4 = 6;
                constexpr int ARTY_MOVE_P4 = 5;
                constexpr int ARTY_MIN_P4 = 2;
                constexpr int ARTY_MAX_P4 = 3;
                constexpr MilliFunds CRUISER_COST_P4 = 18'000'000;
                constexpr MilliFunds SUB_COST_P4 = 20'000'000;
                constexpr MilliFunds BCOPTER_COST_P4 = 9'000'000;
                constexpr MilliFunds TANK_COST_P4 = 7'000'000;
                constexpr MilliFunds ARTY_COST_P4 = 6'000'000;
                constexpr MilliFunds HACHI_TODAY_COST = 3'500'000;
                constexpr MilliFunds HACHI_TOMORROW_COST = 6'300'000;
                constexpr MilliFunds FUNDS_FOUR_K = 4'000'000;
                constexpr MilliFunds FUNDS_TWENTY_K = 20'000'000;
                constexpr double CR_VS_SUB_P4 = 90.0;
                constexpr double CR_VS_HELI_P4 = 115.0;
                constexpr double ARTY_VS_TANK_P4 = 70.0;
                constexpr double TANK_VS_TANK_P4 = 40.0;
                constexpr double REPAIR_ZERO = 0.0;
                constexpr double REPAIR_THREE = 3.0;
                constexpr TilePoint FAC_P4{1, 1};
                constexpr TilePoint EN_ADJ_P4{3, 1};
                constexpr TilePoint EN_FAR1_P4{4, 1};
                constexpr TilePoint EN_FAR2_P4{5, 1};

                MobilityCostGrid gP4(P4_W, P4_H);
                for (int y = 0; y < P4_H; ++y)
                    for (int x = 0; x < P4_W; ++x)
                        gP4.setTileCost(x, y, 1);

                // #7: Empty live enemy gun (0 first-strike) vs 1-shell gun (70% first-strike) on factory pad.
                const auto evalPadThreat = [&](double enemyPadStrike) -> MilliFunds {
                    ProductionModelInput inp;
                    inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                    inp.width = P4_W;
                    inp.height = P4_H;
                    inp.horizonTurns = HORIZON_P4;
                    inp.currentFunds = FUNDS_TWENTY_K;
                    inp.nextTurnIncome = FUNDS_TWENTY_K;
                    inp.grids = {gP4};
                    ProductionEnemyUnit eArty;
                    eArty.knowledgeUnitIndex = 0;
                    eArty.tile = EN_ADJ_P4;
                    eArty.gridId = 0;
                    eArty.replacementCost = SUB_COST_P4;
                    eArty.hp = FULL_HP;
                    eArty.movementPoints = ARTY_MOVE_P4;
                    eArty.minRange = ARTY_MIN_P4;
                    eArty.maxRange = ARTY_MAX_P4;
                    eArty.canMoveAndFire = false;
                    inp.enemies.push_back(eArty);
                    ProductionUnitTemplate tmpl;
                    tmpl.unitId = QStringLiteral("LIGHT_TANK");
                    tmpl.cost = TANK_COST_P4;
                    tmpl.movementPoints = TANK_MOVE_P4;
                    tmpl.minRange = 1;
                    tmpl.maxRange = 1;
                    tmpl.canMoveAndFire = true;
                    tmpl.hasWeapons = true;
                    tmpl.gridId = 0;
                    tmpl.baseDamageVsEnemy = {ARTY_VS_TANK_P4};
                    tmpl.returnDamageFromEnemy = {0.0};
                    tmpl.enemyFirstStrikeVsMe = {enemyPadStrike};
                    tmpl.counterDamageWhenStruck = {0.0};
                    inp.templates.push_back(tmpl);
                    UnifiedProductionSite site;
                    site.tile = FAC_P4;
                    site.owner = OwnerSign::Ours;
                    site.buildingId = QStringLiteral("FACTORY");
                    site.buildableTemplateIndices = {0};
                    site.enemyCanStrikeInE0 = {1};
                    inp.sites.push_back(site);
                    UnifiedProductionModel model(std::move(inp));
                    const std::array<TilePoint, 1> openFac{FAC_P4};
                    const ProductionPlan plan = model.planBuilds(openFac, FUNDS_TWENTY_K);
                    return plan.orders.empty() ? 0 : plan.orders.front().utility;
                };
                const MilliFunds padEmptyGun = evalPadThreat(0.0);
                const MilliFunds padLoadedGun = evalPadThreat(ARTY_VS_TANK_P4);
                expect(padEmptyGun > padLoadedGun,
                       "v57_c4_7: live enemy gun with 0 ammo deals zero pad threat vs loaded gun");

                // #8: Cruiser dual magazines (1 torpedo vs Sub + unlimited AA vs 2 B-Copters) beats 1 shared ammo.
                const auto evalCruiserAmmo = [&](bool dualMag) -> MilliFunds {
                    ProductionModelInput inp;
                    inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                    inp.width = P4_W;
                    inp.height = P4_H;
                    inp.horizonTurns = HORIZON_P4;
                    inp.currentFunds = FUNDS_TWENTY_K;
                    inp.nextTurnIncome = FUNDS_TWENTY_K;
                    inp.grids = {gP4};
                    ProductionEnemyUnit eSub;
                    eSub.knowledgeUnitIndex = 0;
                    eSub.tile = EN_ADJ_P4;
                    eSub.gridId = 0;
                    eSub.replacementCost = SUB_COST_P4;
                    eSub.hp = FULL_HP;
                    eSub.movementPoints = CRUISER_MOVE_P4;
                    eSub.canMoveAndFire = true;
                    ProductionEnemyUnit eHeli1 = eSub;
                    eHeli1.knowledgeUnitIndex = 1;
                    eHeli1.tile = EN_FAR1_P4;
                    eHeli1.replacementCost = BCOPTER_COST_P4;
                    ProductionEnemyUnit eHeli2 = eHeli1;
                    eHeli2.knowledgeUnitIndex = 2;
                    eHeli2.tile = EN_FAR2_P4;
                    inp.enemies = {eSub, eHeli1, eHeli2};
                    ProductionUnitTemplate tmpl;
                    tmpl.unitId = QStringLiteral("CRUISER");
                    tmpl.cost = CRUISER_COST_P4;
                    tmpl.movementPoints = CRUISER_MOVE_P4;
                    tmpl.minRange = 1;
                    tmpl.maxRange = 1;
                    tmpl.canMoveAndFire = true;
                    tmpl.hasWeapons = true;
                    tmpl.maxAmmo = 1;
                    if (dualMag)
                    {
                        tmpl.maxAmmo1 = 1;
                        tmpl.maxAmmo2 = 0;
                        tmpl.weaponSlotVsEnemy = {1, 2, 2};
                    }
                    tmpl.gridId = 0;
                    tmpl.baseDamageVsEnemy = {CR_VS_SUB_P4, CR_VS_HELI_P4, CR_VS_HELI_P4};
                    tmpl.returnDamageFromEnemy = {0.0, 0.0, 0.0};
                    tmpl.enemyFirstStrikeVsMe = {0.0, 0.0, 0.0};
                    tmpl.counterDamageWhenStruck = {0.0, 0.0, 0.0};
                    inp.templates.push_back(tmpl);
                    UnifiedProductionSite site;
                    site.tile = FAC_P4;
                    site.owner = OwnerSign::Ours;
                    site.buildingId = QStringLiteral("HARBOUR");
                    site.buildableTemplateIndices = {0};
                    inp.sites.push_back(site);
                    UnifiedProductionModel model(std::move(inp));
                    const std::array<TilePoint, 1> openPort{FAC_P4};
                    const ProductionPlan plan = model.planBuilds(openPort, FUNDS_TWENTY_K);
                    return plan.orders.empty() ? 0 : plan.orders.front().combatGain;
                };
                const MilliFunds cruiserSingle = evalCruiserAmmo(false);
                const MilliFunds cruiserDual = evalCruiserAmmo(true);
                expect(cruiserDual > cruiserSingle,
                       "v57_c4_8: Cruiser dual magazines keep unlimited AA available after spending 1 anti-sub torpedo");

                // #11: Enemy on Depot (repairStepsOnTile = 0.0) yields strictly higher combat gain than Rachel City (3.0).
                constexpr int HORIZON_FOUR_P4 = 4;
                const auto evalEnemyRepair = [&](double repairSteps) -> MilliFunds {
                    ProductionModelInput inp;
                    inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                    inp.width = P4_W;
                    inp.height = P4_H;
                    inp.horizonTurns = HORIZON_FOUR_P4;
                    inp.currentFunds = FUNDS_TWENTY_K;
                    inp.nextTurnIncome = FUNDS_TWENTY_K;
                    inp.grids = {gP4};
                    ProductionEnemyUnit eTank;
                    eTank.knowledgeUnitIndex = 0;
                    eTank.tile = EN_ADJ_P4;
                    eTank.gridId = 0;
                    eTank.replacementCost = SUB_COST_P4;
                    eTank.hp = FULL_HP;
                    eTank.movementPoints = TANK_MOVE_P4;
                    eTank.canMoveAndFire = true;
                    eTank.repairsOnTile = true;
                    eTank.repairStepsOnTile = repairSteps;
                    inp.enemies.push_back(eTank);
                    ProductionUnitTemplate tmpl;
                    tmpl.unitId = QStringLiteral("LIGHT_TANK");
                    tmpl.cost = TANK_COST_P4;
                    tmpl.movementPoints = TANK_MOVE_P4;
                    tmpl.minRange = 1;
                    tmpl.maxRange = 1;
                    tmpl.canMoveAndFire = true;
                    tmpl.hasWeapons = true;
                    tmpl.gridId = 0;
                    tmpl.baseDamageVsEnemy = {TANK_VS_TANK_P4};
                    tmpl.returnDamageFromEnemy = {TANK_VS_TANK_P4};
                    tmpl.enemyFirstStrikeVsMe = {0.0};
                    tmpl.counterDamageWhenStruck = {0.0};
                    inp.templates.push_back(tmpl);
                    UnifiedProductionSite site;
                    site.tile = FAC_P4;
                    site.owner = OwnerSign::Ours;
                    site.buildingId = QStringLiteral("FACTORY");
                    site.buildableTemplateIndices = {0};
                    inp.sites.push_back(site);
                    UnifiedProductionModel model(std::move(inp));
                    const std::array<TilePoint, 1> openFac{FAC_P4};
                    const ProductionPlan plan = model.planBuilds(openFac, FUNDS_TWENTY_K);
                    return plan.orders.empty() ? 0 : plan.orders.front().combatGain;
                };
                const MilliFunds combatDepot = evalEnemyRepair(REPAIR_ZERO);
                const MilliFunds combatRachel = evalEnemyRepair(REPAIR_THREE);
                expect(combatDepot > combatRachel,
                       "v57_c4_11: enemy on 0-HP Depot takes strictly more net combat loss than on 3-HP Rachel City");

                // #12: Post-power tomorrow cost ($6.3k) prevents tomorrow's $4k wallet from falsely budgeting a $3.5k Hachi Tank.
                const auto evalFutureCostModel = [&](MilliFunds futureTankCost) -> MilliFunds {
                    ProductionModelInput inp;
                    inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                    inp.width = P4_W;
                    inp.height = P4_H;
                    inp.horizonTurns = HORIZON_P4;
                    inp.currentFunds = 0;
                    inp.nextTurnIncome = FUNDS_FOUR_K;
                    inp.grids = {gP4};
                    ProductionEnemyUnit eTank;
                    eTank.knowledgeUnitIndex = 0;
                    eTank.tile = EN_ADJ_P4;
                    eTank.gridId = 0;
                    eTank.replacementCost = TANK_COST_P4;
                    eTank.hp = FULL_HP;
                    eTank.movementPoints = TANK_MOVE_P4;
                    eTank.canMoveAndFire = true;
                    inp.enemies.push_back(eTank);
                    ProductionUnitTemplate tmpl;
                    tmpl.unitId = QStringLiteral("LIGHT_TANK");
                    tmpl.cost = HACHI_TODAY_COST;
                    tmpl.futureCost = futureTankCost;
                    tmpl.movementPoints = TANK_MOVE_P4;
                    tmpl.minRange = 1;
                    tmpl.maxRange = 1;
                    tmpl.canMoveAndFire = true;
                    tmpl.hasWeapons = true;
                    tmpl.gridId = 0;
                    tmpl.baseDamageVsEnemy = {ARTY_VS_TANK_P4};
                    tmpl.returnDamageFromEnemy = {0.0};
                    tmpl.enemyFirstStrikeVsMe = {0.0};
                    tmpl.counterDamageWhenStruck = {0.0};
                    inp.templates.push_back(tmpl);
                    UnifiedProductionSite site;
                    site.tile = FAC_P4;
                    site.owner = OwnerSign::Ours;
                    site.buildingId = QStringLiteral("FACTORY");
                    site.buildableTemplateIndices = {0};
                    inp.sites.push_back(site);
                    UnifiedProductionModel model(std::move(inp));
                    const std::array<TilePoint, 1> openFac{FAC_P4};
                    return model.planBuilds(openFac, 0).tomorrowUtility;
                };
                const MilliFunds valDiscountedTomorrow = evalFutureCostModel(HACHI_TODAY_COST);
                const MilliFunds valExpiredTomorrow = evalFutureCostModel(HACHI_TOMORROW_COST);
                expect(valDiscountedTomorrow > 0 && valExpiredTomorrow == 0,
                       "v57_c4_12: Wave-1+ shopping uses post-power futureCost ($6.3k unaffordable at $4k tomorrow vs $3.5k today)");
            }

            // T1: 5,000 rapid alternating wide(16) -> narrow(2) -> wide(16) batches on UnifiedThreadPool execute every item exactly once.
            {
                constexpr int STRESS_ITERS = 5000;
                constexpr int WIDE_ITEMS = 16;
                constexpr int NARROW_ITEMS = 2;
                constexpr int WIDE_THREADS = 8;
                constexpr int NARROW_THREADS = 2;
                constexpr int STRESS_CYCLE = 3;
                std::array<std::atomic<int>, WIDE_ITEMS> counts{};
                bool allExact = true;
                for (int iter = 0; iter < STRESS_ITERS && allExact; ++iter)
                {
                    const int step = iter % STRESS_CYCLE;
                    const bool wide = (step != 1);
                    const int n = wide ? WIDE_ITEMS : NARROW_ITEMS;
                    const int t = wide ? WIDE_THREADS : NARROW_THREADS;
                    for (int i = 0; i < n; ++i)
                        counts[static_cast<std::size_t>(i)].store(0, std::memory_order_relaxed);
                    UnifiedThreadPool::instance().parallelFor(n, t, [&](int, int idx) {
                        counts[static_cast<std::size_t>(idx)].fetch_add(1, std::memory_order_relaxed);
                    });
                    for (int i = 0; i < n; ++i)
                    {
                        if (counts[static_cast<std::size_t>(i)].load(std::memory_order_relaxed) != 1)
                        {
                            allExact = false;
                            break;
                        }
                    }
                }
                expect(allExact,
                       "v57_t1_pool_stress: 5,000 alternating wide(16)->narrow(2)->wide(16) UnifiedThreadPool batches execute every item exactly once");
            }

            // P3-Search: Artillery parked on neutral city vacates so adjacent friendly Infantry executes MOVE_AND_CAPTURE same turn.
            {
                constexpr int BV_W = 6;
                constexpr int BV_H = 3;
                constexpr int SESS_BV = 9573;
                constexpr int ID_ARTY_BV = 57301;
                constexpr int ID_INF_BV = 57302;
                constexpr int ARTY_MOVE_BV = 5;
                constexpr int ARTY_MIN_BV = 2;
                constexpr int ARTY_MAX_BV = 3;
                constexpr int RAW_TOWN_INC_BV = 1000;
                constexpr MilliFunds ARTY_COST_BV = 6'000'000;
                constexpr MilliFunds MILLI_PER_FUND_BV = 1000;
                constexpr TilePoint INF_START_BV{1, 0};
                constexpr TilePoint CITY_POS_BV{2, 0};
                constexpr TilePoint ARTY_VACATE_BV{3, 0};

                MobilityCostGrid bvG(BV_W, BV_H);
                for (int y = 0; y < BV_H; ++y)
                    for (int x = 0; x < BV_W; ++x)
                        bvG.setTileCost(x, y, 1);
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = BV_W;
                loc.height = BV_H;
                loc.grids = {bvG};
                CombatPawn pArty = makePawn(ID_ARTY_BV, CITY_POS_BV, ARTY_MOVE_BV, ARTY_COST_BV, false);
                CombatPawn pInf = makePawn(ID_INF_BV, INF_START_BV, CAP_MOVE, INF_COST, false);
                pInf.capper = true;
                loc.units = {pArty, pInf};
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [](int, int, int) -> double { return 0.0; };
                loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };
                KnownUnit kArty = makeKnownUnit(CITY_POS_BV, 0, ARTY_MOVE_BV, ARTY_MIN_BV, ARTY_MAX_BV, false, true);
                KnownUnit kInf = makeKnownUnit(INF_START_BV, 0, CAP_MOVE, 1, 1, true, true);
                kInf.canCapture = true;
                kInf.captureRate = UNIT_HP_STEPS;
                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(BV_W, BV_H, {kArty, kInf});
                PropertyFacts neutCity;
                neutCity.buildingIndex = 0;
                neutCity.x = CITY_POS_BV.x;
                neutCity.y = CITY_POS_BV.y;
                neutCity.buildingId = QStringLiteral("TOWN");
                neutCity.ownerId = NO_OWNER;
                neutCity.visible = true;
                neutCity.baseIncome = RAW_TOWN_INC_BV;
                neutCity.incomePerTurn = RAW_TOWN_INC_BV;
                neutCity.rawIncomePerTurn = RAW_TOWN_INC_BV;
                neutCity.capturable = true;
                const std::vector<PropertyFacts> props{neutCity};
                std::vector<CandidateBundle> artyCands{
                    makePosBundle(0, CITY_POS_BV, CITY_POS_BV, ARTY_COST_BV, FULL_HP),
                    makePosBundle(0, CITY_POS_BV, ARTY_VACATE_BV, ARTY_COST_BV, FULL_HP),
                };
                CandidateBundle infCap = makePosBundle(1, INF_START_BV, CITY_POS_BV, INF_COST, FULL_HP);
                {
                    CaptureFacts cf;
                    cf.income = {RAW_TOWN_INC_BV * MILLI_PER_FUND_BV, 0};
                    cf.ownerBefore = OwnerSign::Neutral;
                    cf.ownerAfter = OwnerSign::Ours;
                    cf.turnsUntilOwned = 1;
                    infCap.bundle.components.push_back(captureComponent(cf));
                }
                std::vector<CandidateBundle> infCands{
                    makePosBundle(1, INF_START_BV, INF_START_BV, INF_COST, FULL_HP),
                    infCap,
                };
                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{ID_ARTY_BV, CITY_POS_BV}, {ID_INF_BV, INF_START_BV}};
                in.actors = {{0, ID_ARTY_BV, artyCands}, {1, ID_INF_BV, infCands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_ARTY_BV, artyCands[0]));
                tp.claimDestination(a0, CITY_POS_BV);
                const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_INF_BV, infCands[0]));
                tp.claimDestination(a1, INF_START_BV);
                const std::vector<MasterActorSelection> sel{
                    {ID_ARTY_BV, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                    {ID_INF_BV, a1, 0, MasterActorRole::Mutable, 0},
                };
                const auto ord = tp.executionOrder().order;
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = SESS_BV, .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                });
                expect(built.problem.has_value(), "v57_p3_blocker_vacate(a): Artillery-on-neutral-city problem builds");
                if (built.problem)
                {
                    const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                        .width = BV_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                        .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                        .rowX = INF_START_BV.x, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                        .columns = {{CITY_POS_BV.x, INF_COST, OwnerSign::Neutral}},
                    });
                    const ReplyBoard board{.width = BV_W, .height = BV_H, .combat = locPtr};
                    std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                    loc.workLeft = &work;
                    const std::vector<int> start{0, 0};
                    const std::vector<int> emptyFixed;
                    const auto res = optimizeUnifiedTeam(
                        *built.problem, know, field, props, loc, board, start, emptyFixed,
                        1, work, dummyHq, dummySlots, allowAll);
                    expect(res.bestScore.valid && res.bestTeam.size() == 2 &&
                               res.bestTeam[0] == 1 && res.bestTeam[1] == 1,
                           "v57_p3_blocker_vacate(b): Artillery vacates neutral city so adjacent Infantry executes MOVE_AND_CAPTURE same turn");
                }
            }

            // W1-Search: Active partial capture (capturePoints > 0, surviving E0) is never pushed off by an advancing non-capper.
            {
                constexpr int W1_W = 6;
                constexpr int W1_H = 3;
                constexpr int SESS_W1 = 9574;
                constexpr int ID_INF_W1 = 57401;
                constexpr int ID_TANK_W1 = 57402;
                constexpr int ID_ENEMY_W1 = 57403;
                constexpr int TANK_MOVE_W1 = 6;
                constexpr int RAW_TOWN_INC_W1 = 1000;
                constexpr MilliFunds TANK_COST_W1 = 7'000'000;
                constexpr MilliFunds MILLI_PER_FUND_W1 = 1000;
                constexpr TilePoint TANK_START_W1{0, 0};
                constexpr TilePoint TANK_ADJ_W1{1, 0};
                constexpr TilePoint CITY_POS_W1{2, 0};
                constexpr TilePoint INF_VACATE_W1{3, 0};
                constexpr TilePoint ENEMY_POS_W1{5, 0};

                MobilityCostGrid w1G(W1_W, W1_H);
                for (int y = 0; y < W1_H; ++y)
                    for (int x = 0; x < W1_W; ++x)
                        w1G.setTileCost(x, y, 1);
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = W1_W;
                loc.height = W1_H;
                loc.grids = {w1G};
                CombatPawn pInf = makePawn(ID_INF_W1, CITY_POS_W1, CAP_MOVE, INF_COST, false);
                pInf.capper = true;
                CombatPawn pTank = makePawn(ID_TANK_W1, TANK_START_W1, TANK_MOVE_W1, TANK_COST_W1, false);
                CombatPawn pEnemy = makePawn(ID_ENEMY_W1, ENEMY_POS_W1, CAP_MOVE, INF_COST, true);
                loc.units = {pInf, pTank, pEnemy};
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [](int, int, int) -> double { return 0.0; };
                loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };
                KnownUnit kInf = makeKnownUnit(CITY_POS_W1, 0, CAP_MOVE, 1, 1, true, true);
                kInf.canCapture = true;
                kInf.captureRate = UNIT_HP_STEPS;
                kInf.capturePoints = UNIT_HP_STEPS;
                KnownUnit kTank = makeKnownUnit(TANK_START_W1, 0, TANK_MOVE_W1, 1, 1, true, true);
                KnownUnit kEnemy = makeKnownUnit(ENEMY_POS_W1, 1, CAP_MOVE, 1, 1, true, true);
                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(W1_W, W1_H, {kInf, kTank, kEnemy});
                PropertyFacts neutCity;
                neutCity.buildingIndex = 0;
                neutCity.x = CITY_POS_W1.x;
                neutCity.y = CITY_POS_W1.y;
                neutCity.buildingId = QStringLiteral("TOWN");
                neutCity.ownerId = NO_OWNER;
                neutCity.visible = true;
                neutCity.baseIncome = RAW_TOWN_INC_W1;
                neutCity.incomePerTurn = RAW_TOWN_INC_W1;
                neutCity.rawIncomePerTurn = RAW_TOWN_INC_W1;
                neutCity.capturable = true;
                neutCity.capturerIndex = 0;
                neutCity.capturePoints = UNIT_HP_STEPS;
                const std::vector<PropertyFacts> props{neutCity};
                CandidateBundle infStayCap = makePosBundle(0, CITY_POS_W1, CITY_POS_W1, INF_COST, FULL_HP);
                {
                    CaptureFacts cf;
                    cf.income = {RAW_TOWN_INC_W1 * MILLI_PER_FUND_W1, 0};
                    cf.ownerBefore = OwnerSign::Neutral;
                    cf.ownerAfter = OwnerSign::Ours;
                    cf.turnsUntilOwned = 0;
                    infStayCap.bundle.components.push_back(captureComponent(cf));
                }
                std::vector<CandidateBundle> infCands{
                    makePosBundle(0, CITY_POS_W1, CITY_POS_W1, INF_COST, FULL_HP),
                    infStayCap,
                    makePosBundle(0, CITY_POS_W1, INF_VACATE_W1, INF_COST, FULL_HP),
                };
                std::vector<CandidateBundle> tankCands{
                    makePosBundle(1, TANK_START_W1, TANK_START_W1, TANK_COST_W1, FULL_HP),
                    makePosBundle(1, TANK_START_W1, TANK_ADJ_W1, TANK_COST_W1, FULL_HP),
                    makePosBundle(1, TANK_START_W1, CITY_POS_W1, TANK_COST_W1, FULL_HP),
                };
                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{ID_INF_W1, CITY_POS_W1}, {ID_TANK_W1, TANK_START_W1}, {ID_ENEMY_W1, ENEMY_POS_W1}};
                in.actors = {{0, ID_INF_W1, infCands}, {1, ID_TANK_W1, tankCands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_INF_W1, infCands[0]));
                tp.claimDestination(a0, CITY_POS_W1);
                const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_TANK_W1, tankCands[0]));
                tp.claimDestination(a1, TANK_START_W1);
                const std::vector<MasterActorSelection> sel{
                    {ID_INF_W1, a0, 0, MasterActorRole::Mutable, 0},
                    {ID_TANK_W1, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                };
                const auto ord = tp.executionOrder().order;
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = SESS_W1, .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                });
                expect(built.problem.has_value(), "v57_w1_protect_partial_cap(a): active partial capture problem builds");
                if (built.problem)
                {
                    const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                        .width = W1_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                        .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                        .rowX = CITY_POS_W1.x, .carried = UNIT_HP_STEPS, .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                        .columns = {{CITY_POS_W1.x, INF_COST, OwnerSign::Neutral}},
                    });
                    const ReplyBoard board{.width = W1_W, .height = W1_H, .combat = locPtr};
                    std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                    loc.workLeft = &work;
                    const std::vector<int> start{0, 0};
                    const std::vector<int> emptyFixed;
                    const auto res = optimizeUnifiedTeam(
                        *built.problem, know, field, props, loc, board, start, emptyFixed,
                        1, work, dummyHq, dummySlots, allowAll);
                    expect(res.bestScore.valid && res.bestTeam.size() == 2 &&
                               res.bestTeam[0] == 1 && res.bestTeam[1] != 2,
                           "v57_w1_protect_partial_cap(b): active partial capture is kept and not pushed off by advancing tank");
                }
            }

            // W2-Search: Same-turn LOAD+UNLOAD onto a tile directly reachable by the passenger is never selected.
            {
                constexpr int W2_W = 6;
                constexpr int W2_H = 3;
                constexpr int SESS_W2 = 9575;
                constexpr int ID_APC_W2 = 57501;
                constexpr int ID_INF_W2 = 57502;
                constexpr int ID_TANK_W2 = 57503;
                constexpr int APC_MOVE_W2 = 6;
                constexpr int TANK_MOVE_W2 = 6;
                constexpr MilliFunds APC_COST_W2 = 5'000'000;
                constexpr MilliFunds TANK_COST_W2 = 7'000'000;
                constexpr TilePoint APC_START_W2{1, 1};
                constexpr TilePoint INF_START_W2{2, 0};
                constexpr TilePoint NOOP_DROP_W2{2, 1};
                constexpr TilePoint APC_DROP_FROM_W2{3, 1};
                constexpr TilePoint TANK_START_W2{0, 1};
                constexpr TilePoint CITY_FAR_W2{5, 0};
                constexpr int RAW_TOWN_INC_W2 = 1000;

                MobilityCostGrid w2G(W2_W, W2_H);
                for (int y = 0; y < W2_H; ++y)
                    for (int x = 0; x < W2_W; ++x)
                        w2G.setTileCost(x, y, 1);
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = W2_W;
                loc.height = W2_H;
                loc.grids = {w2G};
                CombatPawn pApc = makePawn(ID_APC_W2, APC_START_W2, APC_MOVE_W2, APC_COST_W2, false);
                pApc.hasNativeWeapon = false;
                pApc.loadingPlace = 1;
                pApc.transportCapacity = true;
                pApc.compatiblePassengerKis = {1};
                CombatPawn pInf = makePawn(ID_INF_W2, INF_START_W2, CAP_MOVE, INF_COST, false);
                pInf.capper = true;
                CombatPawn pTank = makePawn(ID_TANK_W2, TANK_START_W2, TANK_MOVE_W2, TANK_COST_W2, false);
                loc.units = {pApc, pInf, pTank};
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [](int, int, int) -> double { return 0.0; };
                loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };
                KnownUnit kApc = makeKnownUnit(APC_START_W2, 0, APC_MOVE_W2, 0, 0, false, false);
                KnownUnit kInf = makeKnownUnit(INF_START_W2, 0, CAP_MOVE, 1, 1, true, true);
                kInf.canCapture = true;
                kInf.captureRate = UNIT_HP_STEPS;
                KnownUnit kTank = makeKnownUnit(TANK_START_W2, 0, TANK_MOVE_W2, 1, 1, true, true);
                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(W2_W, W2_H, {kApc, kInf, kTank});
                PropertyFacts farCity;
                farCity.buildingIndex = 0;
                farCity.x = CITY_FAR_W2.x;
                farCity.y = CITY_FAR_W2.y;
                farCity.buildingId = QStringLiteral("TOWN");
                farCity.ownerId = NO_OWNER;
                farCity.visible = true;
                farCity.baseIncome = RAW_TOWN_INC_W2;
                farCity.incomePerTurn = RAW_TOWN_INC_W2;
                farCity.rawIncomePerTurn = RAW_TOWN_INC_W2;
                farCity.capturable = true;
                const std::vector<PropertyFacts> props{farCity};
                CandidateBundle apcWait = makePosBundle(0, APC_START_W2, APC_START_W2, APC_COST_W2, FULL_HP);
                CandidateBundle apcNoopUnload = makePosBundle(0, APC_START_W2, APC_DROP_FROM_W2, APC_COST_W2, FULL_HP);
                {
                    ServiceFacts sf;
                    sf.serviceKind = ServiceActionKind::Unload;
                    sf.cargoKnowledgeIndex = 1;
                    sf.partnerUnitId = 1;
                    sf.unloadTile = NOOP_DROP_W2;
                    sf.cargoSlot = 0;
                    apcNoopUnload.bundle.components.push_back(serviceComponent(sf));
                }
                CandidateBundle apcMove = makePosBundle(0, APC_START_W2, APC_DROP_FROM_W2, APC_COST_W2, FULL_HP);
                CandidateBundle infWait = makePosBundle(1, INF_START_W2, INF_START_W2, INF_COST, FULL_HP);
                CandidateBundle infDirect = makePosBundle(1, INF_START_W2, NOOP_DROP_W2, INF_COST, FULL_HP);
                CandidateBundle infLoad = makePosBundle(1, INF_START_W2, APC_START_W2, INF_COST, FULL_HP);
                {
                    ServiceFacts sf;
                    sf.partnerUnitId = 0;
                    sf.serviceKind = ServiceActionKind::Load;
                    sf.transportSlotsAvailable = 1;
                    infLoad.bundle.components.push_back(serviceComponent(sf));
                }
                CandidateBundle tankWait = makePosBundle(2, TANK_START_W2, TANK_START_W2, TANK_COST_W2, FULL_HP);
                CandidateBundle tankTakeApc = makePosBundle(2, TANK_START_W2, APC_START_W2, TANK_COST_W2, FULL_HP);
                std::vector<CandidateBundle> apcCands{apcWait, apcNoopUnload, apcMove};
                std::vector<CandidateBundle> infCands{infWait, infDirect, infLoad};
                std::vector<CandidateBundle> tankCands{tankWait, tankTakeApc};
                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{ID_APC_W2, APC_START_W2}, {ID_INF_W2, INF_START_W2}, {ID_TANK_W2, TANK_START_W2}};
                in.actors = {{0, ID_APC_W2, apcCands}, {1, ID_INF_W2, infCands}, {2, ID_TANK_W2, tankCands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_APC_W2, apcCands[0]));
                tp.claimDestination(a0, APC_START_W2);
                const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_INF_W2, infCands[0]));
                tp.claimDestination(a1, INF_START_W2);
                const auto a2 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_TANK_W2, tankCands[0]));
                tp.claimDestination(a2, TANK_START_W2);
                const std::vector<MasterActorSelection> sel{
                    {ID_APC_W2, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                    {ID_INF_W2, a1, 0, MasterActorRole::Mutable, 0},
                    {ID_TANK_W2, a2, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                };
                const auto ord = tp.executionOrder().order;
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = SESS_W2, .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                });
                expect(built.problem.has_value(), "v57_w2_noop_load_unload(a): same-turn noop load-unload problem builds");
                if (built.problem)
                {
                    const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                        .width = W2_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                        .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                        .rowX = INF_START_W2.x, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                        .columns = {{CITY_FAR_W2.x, INF_COST, OwnerSign::Neutral}},
                    });
                    const ReplyBoard board{.width = W2_W, .height = W2_H, .combat = locPtr};
                    std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                    loc.workLeft = &work;
                    const std::vector<int> start{0, 0, 0};
                    const std::vector<int> emptyFixed;
                    const auto res = optimizeUnifiedTeam(
                        *built.problem, know, field, props, loc, board, start, emptyFixed,
                        1, work, dummyHq, dummySlots, allowAll);
                    constexpr std::size_t EXPECTED_ACTORS_W2 = 3;
                    expect(res.bestScore.valid && res.bestTeam.size() == EXPECTED_ACTORS_W2 &&
                               !(res.bestTeam[0] == 1 && res.bestTeam[1] == 2),
                           "v57_w2_noop_load_unload(b): same-turn LOAD+UNLOAD onto passenger-reachable tile is never chosen");
                }
            }

            // v58_1: Exact turn-stepped mountain MP ETA (3 cost-2 mountains for MP=3 takes 3 turns, not ceil(6/3)=2).
            {
                constexpr int MTN_W = 7;
                constexpr int MTN_H = 1;
                constexpr int MTN_MP = 3;
                constexpr int MTN_TILE_COST = 2;
                constexpr int MTN_DEST_X = 3;
                constexpr int PLAIN_DEST_X = 6;
                constexpr int MTN_HORIZON = 6;
                constexpr int UNIT_TYPE_INF_V58 = 4;
                constexpr MilliFunds CITY_INC_V58 = 1'000'000;
                constexpr MilliFunds BUDGET_V58 = 5'000'000;

                MobilityCostGrid mtnGrid(MTN_W, MTN_H);
                MobilityCostGrid plainGrid(MTN_W, MTN_H);
                for (int x = 0; x < MTN_W; ++x)
                {
                    plainGrid.setTileCost(x, 0, 1);
                    mtnGrid.setTileCost(x, 0, (x >= 1 && x <= MTN_DEST_X) ? MTN_TILE_COST : 1);
                }
                ActivationField actMtn;
                actMtn.build(mtnGrid, TilePoint{0, 0}, MTN_MP, UNBOUNDED_ACTIVATIONS, {TilePoint{MTN_DEST_X, 0}});
                ActivationField actPlain;
                actPlain.build(plainGrid, TilePoint{0, 0}, MTN_MP, UNBOUNDED_ACTIVATIONS, {TilePoint{PLAIN_DEST_X, 0}});
                constexpr std::int32_t EXPECTED_MTN_TURNS = 3;
                constexpr std::int32_t EXPECTED_PLAIN_TURNS = 2;
                expect(actMtn.activations(MTN_DEST_X, 0) == EXPECTED_MTN_TURNS &&
                           actPlain.activations(PLAIN_DEST_X, 0) == EXPECTED_PLAIN_TURNS,
                       "v58_1(a): ActivationField scores 3 cost-2 mountains for MP=3 as 3 turns, not ceil(6/3)=2");

                const auto runCapGain = [&](const MobilityCostGrid & g, int cityX) -> MilliFunds {
                    ProductionModelInput inp;
                    inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                    inp.width = MTN_W;
                    inp.height = MTN_H;
                    inp.horizonTurns = MTN_HORIZON;
                    inp.currentFunds = BUDGET_V58;
                    inp.nextTurnIncome = BUDGET_V58;
                    inp.grids = {g};
                    ProductionUnitTemplate inf;
                    inf.unitId = QStringLiteral("INFANTRY");
                    inf.cost = INF_COST;
                    inf.movementPoints = MTN_MP;
                    inf.canCapture = true;
                    inf.captureRate = UNIT_HP_STEPS;
                    inf.hasWeapons = true;
                    inf.unitType = UNIT_TYPE_INF_V58;
                    inf.gridId = 0;
                    inp.templates = {inf};
                    inp.sites.push_back(UnifiedProductionSite{
                        .tile = {0, 0}, .owner = OwnerSign::Ours,
                        .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}});
                    inp.properties.push_back(ProductionCapturableProperty{
                        .tile = {cityX, 0}, .income = CITY_INC_V58,
                        .owner = OwnerSign::Neutral, .claimedTurn = MTN_HORIZON});
                    UnifiedProductionModel model(inp);
                    const std::array<TilePoint, 1> openFac{TilePoint{0, 0}};
                    const ProductionPlan plan = model.planBuilds(openFac, BUDGET_V58);
                    return plan.orders.empty() ? 0 : plan.orders.front().capperGain;
                };
                const MilliFunds mtnGain = runCapGain(mtnGrid, MTN_DEST_X);
                const MilliFunds plainGain = runCapGain(plainGrid, PLAIN_DEST_X);
                expect(mtnGain > 0 && plainGain > mtnGain,
                       "v58_1(b): UnifiedProductionModel exact turn-stepped mountain ETA earns strictly fewer income turns than equal-MP plains");
            }

            // v58_2: General K=3 augmenting-path displacement + enemy-factory handoff (zero 2-unit cap).
            {
                constexpr int K3_W = 6;
                constexpr int K3_H = 3;
                constexpr int SESS_K3 = 9582;
                constexpr int ID_R_K3 = 58201;
                constexpr int ID_A_K3 = 58202;
                constexpr int ID_B_K3 = 58203;
                constexpr int ID_E_K3 = 58204;
                constexpr int RAW_FAC_INC_K3 = 1000;
                constexpr MilliFunds FAC_INC_K3 = 1'000'000;
                constexpr double TANK_DMG_K3 = 55.0;
                constexpr TilePoint R_START_K3{0, 0};
                constexpr TilePoint EFAC_K3{1, 0};
                constexpr TilePoint B_START_K3{2, 0};
                constexpr TilePoint B_SHIFT_K3{3, 0};
                constexpr TilePoint E_POS_K3{0, 2};

                MobilityCostGrid k3G(K3_W, K3_H);
                for (int y = 0; y < K3_H; ++y)
                    for (int x = 0; x < K3_W; ++x)
                        k3G.setTileCost(x, y, 1);
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = K3_W;
                loc.height = K3_H;
                loc.grids = {k3G};
                CombatPawn pR = makePawn(ID_R_K3, R_START_K3, CAP_MOVE, INF_COST, false);
                pR.capper = true;
                CombatPawn pA = makePawn(ID_A_K3, EFAC_K3, TANK_MOVE, TANK_COST, false);
                CombatPawn pB = makePawn(ID_B_K3, B_START_K3, TANK_MOVE, TANK_COST, false);
                CombatPawn pE = makePawn(ID_E_K3, E_POS_K3, 1, TANK_COST, true);
                loc.units = {pR, pA, pB, pE};
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [](int atk, int def, int dist) -> double {
                    return (atk != def && dist == 1) ? TANK_DMG_K3 : 0.0;
                };
                loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };

                KnownUnit kR = makeKnownUnit(R_START_K3, 0, CAP_MOVE, 1, 1, true, true);
                kR.canCapture = true;
                kR.captureRate = UNIT_HP_STEPS;
                KnownUnit kA = makeKnownUnit(EFAC_K3, 0, TANK_MOVE, 1, 1, true, true);
                KnownUnit kB = makeKnownUnit(B_START_K3, 0, TANK_MOVE, 1, 1, true, true);
                KnownUnit kE = makeKnownUnit(E_POS_K3, 1, 1, 1, 1, true, true);
                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(K3_W, K3_H, {kR, kA, kB, kE});

                PropertyFacts eFac;
                eFac.buildingIndex = 0;
                eFac.x = EFAC_K3.x;
                eFac.y = EFAC_K3.y;
                eFac.buildingId = QStringLiteral("FACTORY");
                eFac.canProduce = true;
                eFac.ownerId = 1;
                eFac.visible = true;
                eFac.baseIncome = RAW_FAC_INC_K3;
                eFac.incomePerTurn = RAW_FAC_INC_K3;
                eFac.rawIncomePerTurn = RAW_FAC_INC_K3;
                eFac.capturable = true;
                const std::vector<PropertyFacts> props{eFac};

                CandidateBundle rWait = makePosBundle(0, R_START_K3, R_START_K3, INF_COST, FULL_HP);
                CandidateBundle rCap = makePosBundle(0, R_START_K3, EFAC_K3, INF_COST, FULL_HP);
                {
                    CaptureFacts cf;
                    cf.income = {FAC_INC_K3, 0};
                    cf.ownerBefore = OwnerSign::Enemy;
                    cf.ownerAfter = OwnerSign::Ours;
                    cf.turnsUntilOwned = 0;
                    rCap.bundle.components.push_back(captureComponent(cf));
                }
                std::vector<CandidateBundle> rCands{rWait, rCap};
                std::vector<CandidateBundle> aCands{
                    makePosBundle(1, EFAC_K3, EFAC_K3, TANK_COST, FULL_HP),
                    makePosBundle(1, EFAC_K3, B_START_K3, TANK_COST, FULL_HP),
                };
                std::vector<CandidateBundle> bCands{
                    makePosBundle(2, B_START_K3, B_START_K3, TANK_COST, FULL_HP),
                    makePosBundle(2, B_START_K3, B_SHIFT_K3, TANK_COST, FULL_HP),
                };
                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{ID_R_K3, R_START_K3}, {ID_A_K3, EFAC_K3}, {ID_B_K3, B_START_K3}, {ID_E_K3, E_POS_K3}};
                in.actors = {{0, ID_R_K3, rCands}, {1, ID_A_K3, aCands}, {2, ID_B_K3, bCands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_R_K3, rCands[0]));
                tp.claimDestination(a0, R_START_K3);
                const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_A_K3, aCands[0]));
                tp.claimDestination(a1, EFAC_K3);
                const auto a2 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_B_K3, bCands[0]));
                tp.claimDestination(a2, B_START_K3);
                const std::vector<MasterActorSelection> sel{
                    {ID_R_K3, a0, 0, MasterActorRole::Mutable, 0},
                    {ID_A_K3, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                    {ID_B_K3, a2, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                };
                const auto ord = tp.executionOrder().order;
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = SESS_K3, .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                });
                expect(built.problem.has_value(), "v58_2(a): K=3 enemy-factory augmenting handoff problem builds");
                if (built.problem)
                {
                    const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                        .width = K3_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                        .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                        .rowX = R_START_K3.x, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                        .columns = {{EFAC_K3.x, FAC_INC_K3, OwnerSign::Enemy}},
                    });
                    const ReplyBoard board{.width = K3_W, .height = K3_H, .combat = locPtr};
                    std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                    loc.workLeft = &work;
                    const std::vector<int> start{0, 0, 0};
                    const std::vector<int> emptyFixed;
                    const auto res = optimizeUnifiedTeam(
                        *built.problem, know, field, props, loc, board, start, emptyFixed,
                        1, work, dummyHq, dummySlots, allowAll);
                    constexpr std::size_t EXPECTED_K3_ACTORS = 3;
                    expect(res.bestScore.valid && res.bestTeam.size() == EXPECTED_K3_ACTORS &&
                               res.bestTeam[0] == 1 && res.bestTeam[1] == 1 && res.bestTeam[2] == 1,
                           "v58_2(b): K=3 augmenting chain shifts B->(3,0) and A->(2,0) so R captures enemy factory at (1,0)");
                }
            }
    }
}
