#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O0,no-var-tracking,no-var-tracking-assignments")
#endif
#include "tests/coordinator_ai/v422regression_common.h"

namespace V422RegressionTests
{
    void runShard06(ExpectFn expect)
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

        // 13e. Phase B fuel survival for 10-HP air unit + generic SupportSingle repair/resupply conservation.
        {
            constexpr int FS_W = 8;
            constexpr int FS_H = 3;
            constexpr int ROW_Y = 1;
            constexpr int SESS_FS = 9545;
            constexpr int ID_AIR = 45501;
            constexpr int ID_SUPP = 45502;
            constexpr int ID_ALLY = 45503;
            constexpr int AIR_MOVE = 6;
            constexpr int AIR_FUEL = 7;
            constexpr int AIR_MAX_FUEL = 99;
            constexpr int AIR_DAILY_FUEL = 5;
            constexpr int AIR_MOVE_FUEL = 3;
            constexpr int RAW_TOWN_INC = 1000;
            constexpr MilliFunds AIR_COST = 20'000'000;
            constexpr MilliFunds SUPP_COST = 7'500'000;
            constexpr MilliFunds ALLY_COST = 10'000'000;
            constexpr double DAMAGED_ALLY_HP = 6.0;
            constexpr int DAMAGED_ALLY_STEPS = 6;
            constexpr int ALLY_LOW_FUEL = 10;
            constexpr TilePoint PAD_POS{0, ROW_Y};
            constexpr TilePoint AIR_POS{3, ROW_Y};
            constexpr TilePoint SUPP_POS{2, ROW_Y};
            constexpr TilePoint ALLY_POS{3, ROW_Y};

            MobilityCostGrid openGrid(FS_W, FS_H);
            for (int y = 0; y < FS_H; ++y)
                for (int x = 0; x < FS_W; ++x)
                    openGrid.setTileCost(x, y, 1);

            // 13e-i: 10-HP air unit low on fuel returns to repair pad instead of crashing.
            {
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = FS_W;
                loc.height = FS_H;
                loc.grids = {openGrid};

                CombatPawn pAir = makePawn(ID_AIR, AIR_POS, AIR_MOVE, AIR_COST, false);
                pAir.hasNativeWeapon = true;
                pAir.fuel = AIR_FUEL;
                pAir.maxFuel = AIR_MAX_FUEL;
                pAir.dailyFuelCost = AIR_DAILY_FUEL;
                loc.units = {pAir};
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };
                loc.canRepairOnTerrain = [&](int, TilePoint t) { return t == PAD_POS; };

                KnownUnit kAir = makeKnownUnit(AIR_POS, 0, AIR_MOVE, 1, 1, true, true);
                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(FS_W, FS_H, {kAir});

                PropertyFacts padProp;
                padProp.buildingIndex = 0;
                padProp.x = PAD_POS.x;
                padProp.y = PAD_POS.y;
                padProp.buildingId = QStringLiteral("AIRPORT");
                padProp.ownerId = 0;
                padProp.visible = true;
                padProp.baseIncome = RAW_TOWN_INC;
                padProp.incomePerTurn = RAW_TOWN_INC;
                padProp.rawIncomePerTurn = RAW_TOWN_INC;
                padProp.capturable = true;
                const std::vector<PropertyFacts> props = {padProp};

                CandidateBundle airReturn = makePosBundle(0, AIR_POS, PAD_POS, AIR_COST, FULL_HP);
                airReturn.movementFuelCost = AIR_MOVE_FUEL;
                CandidateBundle airWait = makePosBundle(0, AIR_POS, AIR_POS, AIR_COST, FULL_HP);
                airWait.movementFuelCost = 0;
                std::vector<CandidateBundle> airCands{airReturn, airWait};
                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{ID_AIR, AIR_POS}};
                in.actors = {{0, ID_AIR, airCands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_AIR, airCands[1]));
                tp.claimDestination(a0, AIR_POS);
                const std::vector<MasterActorSelection> sel{{ID_AIR, a0, 1, MasterActorRole::Mutable, NO_STOCK_ROW}};
                const auto ord = tp.executionOrder().order;
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = SESS_FS, .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                });
                expect(built.problem.has_value(), "Phase B 13e-i fuel survival: buildMasterAssignmentProblem succeeds");
                if (built.problem)
                {
                    const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                        .width = FS_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                        .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                        .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                    });
                    const ReplyBoard board{.width = FS_W, .height = FS_H, .combat = locPtr};
                    std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                    loc.workLeft = &work;
                    UnifiedTeamEvaluator eval(*built.problem, know, field, props, loc, board, 1, work, dummyHq, dummySlots);
                    const UnifiedTeamScore scReturn = eval.evaluate(std::array<int, 1>{0});
                    const UnifiedTeamScore scWait = eval.evaluate(std::array<int, 1>{1});
                    expect(scReturn.valid && scWait.valid &&
                               scReturn.worstEconomicValue > scWait.worstEconomicValue + AIR_COST / 2 &&
                               scReturn.strictlyBetterThan(scWait),
                           "Phase B 13e-i fuel survival: 10-HP low-fuel air unit returns to repair pad instead of crashing");
                }
            }

            // 13e-ii: Generic SupportSingle repair + resupply beats waiting beside damaged low-fuel ally.
            {
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = FS_W;
                loc.height = FS_H;
                loc.grids = {openGrid};

                CombatPawn pSupp = makePawn(ID_SUPP, SUPP_POS, AIR_MOVE, SUPP_COST, false);
                pSupp.supportsUnits = true;
                CombatPawn pAlly = makePawn(ID_ALLY, ALLY_POS, AIR_MOVE, ALLY_COST, false, DAMAGED_ALLY_HP);
                pAlly.fuel = ALLY_LOW_FUEL;
                pAlly.maxFuel = AIR_MAX_FUEL;
                pAlly.dailyFuelCost = AIR_DAILY_FUEL;
                loc.units = {pSupp, pAlly};
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };

                KnownUnit kSupp = makeKnownUnit(SUPP_POS, 0, AIR_MOVE, 0, 0, false, false);
                KnownUnit kAlly = makeKnownUnit(ALLY_POS, 0, AIR_MOVE, 1, 1, true, true, DAMAGED_ALLY_STEPS);
                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(FS_W, FS_H, {kSupp, kAlly});
                const std::vector<PropertyFacts> noProps;

                CandidateBundle suppRepair = makePosBundle(0, SUPP_POS, SUPP_POS, SUPP_COST, FULL_HP);
                {
                    ServiceFacts sf;
                    sf.serviceKind = ServiceActionKind::SupportSingle;
                    sf.supportAction = SupportActionCode::SingleFreeRepair;
                    sf.partnerUnitId = 1;
                    sf.partnerKnowledgeIndex = 1;
                    sf.supportTargetTile = ALLY_POS;
                    sf.repairHealSteps = UNIFIED_CITY_REPAIR_STEPS;
                    sf.repairFundsCost = 0;
                    sf.refillsFuel = true;
                    sf.refillsAmmo = true;
                    suppRepair.bundle.components.push_back(serviceComponent(sf));
                }
                CandidateBundle suppWait = makePosBundle(0, SUPP_POS, SUPP_POS, SUPP_COST, FULL_HP);
                std::vector<CandidateBundle> suppCands{suppRepair, suppWait};
                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{ID_SUPP, SUPP_POS}, {ID_ALLY, ALLY_POS}};
                in.actors = {{0, ID_SUPP, suppCands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_SUPP, suppCands[1]));
                tp.claimDestination(a0, SUPP_POS);
                const std::vector<MasterActorSelection> sel{{ID_SUPP, a0, 1, MasterActorRole::Mutable, NO_STOCK_ROW}};
                const auto ord = tp.executionOrder().order;
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = SESS_FS + 1, .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                });
                expect(built.problem.has_value(), "Phase B 13e-ii SupportSingle: buildMasterAssignmentProblem succeeds");
                if (built.problem)
                {
                    const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                        .width = FS_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                        .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                        .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                    });
                    const ReplyBoard board{.width = FS_W, .height = FS_H, .combat = locPtr};
                    std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                    loc.workLeft = &work;
                    UnifiedTeamEvaluator eval(*built.problem, know, field, noProps, loc, board, 1, work, dummyHq, dummySlots);
                    const UnifiedTeamScore scRepair = eval.evaluate(std::array<int, 1>{0});
                    const UnifiedTeamScore scWait = eval.evaluate(std::array<int, 1>{1});
                    expect(scRepair.valid && scWait.valid &&
                               scRepair.worstEconomicValue > scWait.worstEconomicValue &&
                               scRepair.strictlyBetterThan(scWait),
                           "Phase B 13e-ii SupportSingle: generic single-unit repair and fuel resupply beats waiting");
                }
            }
        }

        // 14a. Phase D Part 1: Symmetric local overmatch concedes 1v3 screened blobs while preserving 1v1 even parity.
        {
            constexpr int OV_W = 18;
            constexpr int OV_H = 5;
            constexpr int ROW_Y = 2;
            constexpr int SESS_OV = 9440;
            constexpr int ID_F0 = 44001;
            constexpr int ID_E0 = 44002;
            constexpr int ID_E1 = 44003;
            constexpr int ID_E2 = 44004;
            constexpr TilePoint F_STAY{8, ROW_Y};
            constexpr TilePoint F_RETREAT{2, ROW_Y};
            constexpr TilePoint E_CENTER{16, ROW_Y};
            constexpr TilePoint E_TOP{16, ROW_Y - 1};
            constexpr TilePoint E_BOT{16, ROW_Y + 1};
            constexpr int ENEMY_COUNT_THREE = 3;

            MobilityCostGrid openGrid(OV_W, OV_H);
            for (int y = 0; y < OV_H; ++y)
                for (int x = 0; x < OV_W; ++x)
                    openGrid.setTileCost(x, y, 1);

            const auto runOvermatchCase = [&](int enemyCount, int sessOffset) {
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = OV_W;
                loc.height = OV_H;
                loc.grids = {openGrid};
                loc.units = {makePawn(ID_F0, F_STAY, TANK_MOVE, TANK_COST, false)};
                std::vector<KnownUnit> knownUnits = {makeKnownUnit(F_STAY, 0, TANK_MOVE, 1, 1, true, true)};
                const std::array<std::pair<int, TilePoint>, ENEMY_COUNT_THREE> enemySpecs{{
                    {ID_E0, E_CENTER},
                    {ID_E1, E_TOP},
                    {ID_E2, E_BOT},
                }};
                for (int i = 0; i < enemyCount; ++i)
                {
                    loc.units.push_back(makePawn(enemySpecs[static_cast<std::size_t>(i)].first,
                                                 enemySpecs[static_cast<std::size_t>(i)].second,
                                                 TANK_MOVE, TANK_COST, true));
                    knownUnits.push_back(makeKnownUnit(enemySpecs[static_cast<std::size_t>(i)].second,
                                                       1, TANK_MOVE, 1, 1, true, true));
                }
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [&](int att, int def, int dist) -> double {
                    return (att != def && dist == 1) ? TANK_VS_TANK : 0.0;
                };
                loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };

                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(OV_W, OV_H, knownUnits);
                const std::vector<PropertyFacts> noProps;
                CandidateBundle stayCand = makePosBundle(0, F_STAY, F_STAY, TANK_COST, FULL_HP);
                CandidateBundle retreatCand = makePosBundle(0, F_STAY, F_RETREAT, TANK_COST, FULL_HP);
                std::vector<CandidateBundle> cands{stayCand, retreatCand};

                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{ID_F0, F_STAY}};
                for (int i = 0; i < enemyCount; ++i)
                    in.unitLinks.push_back({enemySpecs[static_cast<std::size_t>(i)].first,
                                            enemySpecs[static_cast<std::size_t>(i)].second});
                in.actors = {{0, ID_F0, cands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_F0, cands[0]));
                tp.claimDestination(a0, F_STAY);
                const std::vector<MasterActorSelection> sel{{ID_F0, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
                const auto ord = tp.executionOrder().order;
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = static_cast<std::uint64_t>(SESS_OV + sessOffset), .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                });
                expect(built.problem.has_value(), "Phase D 14a overmatch: buildMasterAssignmentProblem succeeds");
                struct CaseOut
                {
                    UnifiedTeamScore stay;
                    UnifiedTeamScore retreat;
                    bool concededAtStay{false};
                };
                CaseOut out;
                if (built.problem)
                {
                    const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                        .width = OV_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                        .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                        .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                    });
                    const ReplyBoard board{.width = OV_W, .height = OV_H, .combat = locPtr};
                    std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                    loc.workLeft = &work;
                    UnifiedTeamEvaluator eval(*built.problem, know, field, noProps, loc, board, 1, work, dummyHq, dummySlots);
                    out.retreat = eval.evaluate(std::array<int, 1>{1});
                    out.stay = eval.evaluate(std::array<int, 1>{0});
                    out.concededAtStay = eval.isUnitConceded(0);
                }
                return out;
            };

            const auto res1v3 = runOvermatchCase(ENEMY_COUNT_THREE, 0);
            const auto res1v1 = runOvermatchCase(1, 1);
            expect(res1v3.stay.valid && res1v3.retreat.valid &&
                       res1v3.concededAtStay &&
                       res1v3.retreat.worstEconomicValue > res1v3.stay.worstEconomicValue,
                   "Phase D 14a: 1v3 screened enemy blob concedes friendly Tank and favors retreating");
            expect(res1v1.stay.valid && res1v1.retreat.valid &&
                       !res1v1.concededAtStay &&
                       res1v1.stay.worstEconomicValue > res1v1.retreat.worstEconomicValue,
                   "Phase D 14a: 1v1 even Tank duel stays non-conceded with zero false retreat");
        }

        // 14b. Phase D Part 2 + Day 9 #250: overrun blocks stock nodes, prices multi-turn own-prop overrun, and keeps wounded cp==0 cappers monotonic.
        {
            constexpr int OB_W = 18;
            constexpr int OB_H = 3;
            constexpr int SESS_OB = 9445;
            constexpr int ID_CAP = 44101;
            constexpr int ID_FTANK = 44102;
            constexpr int ID_ET0 = 44103;
            constexpr int ID_ET1 = 44104;
            constexpr int ID_ET2 = 44105;
            constexpr int ID_ECAP = 44106;
            constexpr int RAW_TOWN_INC = 1000;
            constexpr int CAP_X = 1;
            constexpr int CITY_X = 7;
            constexpr int OWN_PROP_X = 6;
            constexpr int ECAP_X = 11;
            constexpr int FTANK_X = 7;
            constexpr int ETANK_X = 15;
            constexpr double INF_VS_INF = 55.0;

            MobilityCostGrid openGrid(OB_W, OB_H);
            for (int y = 0; y < OB_H; ++y)
                for (int x = 0; x < OB_W; ++x)
                    openGrid.setTileCost(x, y, 1);

            // (a) Overrun neutral stock node is blocked when uncovered enemy surplus arrives before capFinishTurn.
            const auto runStockOverrunCase = [&](bool withOverrun, int sessOff) -> std::uint8_t {
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = OB_W;
                loc.height = OB_H;
                loc.grids = {openGrid};

                CombatPawn pCap = makePawn(ID_CAP, {CAP_X, 0}, CAP_MOVE, INF_COST, false);
                pCap.capper = true;
                CombatPawn pFt = makePawn(ID_FTANK, {FTANK_X, 1}, TANK_MOVE, TANK_COST, false);
                loc.units = {pCap, pFt};
                KnownUnit kCap = makeKnownUnit({CAP_X, 0}, 0, CAP_MOVE, 1, 1, true, true);
                kCap.canCapture = true;
                kCap.captureRate = UNIT_HP_STEPS;
                KnownUnit kFt = makeKnownUnit({FTANK_X, 1}, 0, TANK_MOVE, 1, 1, true, true);
                std::vector<KnownUnit> knownUnits = {kCap, kFt};
                if (withOverrun)
                {
                    loc.units.push_back(makePawn(ID_ET0, {ETANK_X, 0}, TANK_MOVE, TANK_COST, true));
                    loc.units.push_back(makePawn(ID_ET1, {ETANK_X, 1}, TANK_MOVE, TANK_COST, true));
                    loc.units.push_back(makePawn(ID_ET2, {ETANK_X, 2}, TANK_MOVE, TANK_COST, true));
                    knownUnits.push_back(makeKnownUnit({ETANK_X, 0}, 1, TANK_MOVE, 1, 1, true, true));
                    knownUnits.push_back(makeKnownUnit({ETANK_X, 1}, 1, TANK_MOVE, 1, 1, true, true));
                    knownUnits.push_back(makeKnownUnit({ETANK_X, 2}, 1, TANK_MOVE, 1, 1, true, true));
                }
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [&](int att, int def, int dist) -> double {
                    if (att == def || dist != 1)
                        return 0.0;
                    if (att == 0)
                        return INF_VS_TANK;
                    if (def == 0)
                        return TANK_VS_INF;
                    return TANK_VS_TANK;
                };
                loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };

                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(OB_W, OB_H, knownUnits);
                const std::vector<PropertyFacts> noProps;
                CandidateBundle capCand = makePosBundle(0, {CAP_X, 0}, {CAP_X, 0}, INF_COST, FULL_HP);
                CandidateBundle ftCand = makePosBundle(1, {FTANK_X, 1}, {FTANK_X, 1}, TANK_COST, FULL_HP);
                std::vector<CandidateBundle> capCands{capCand};
                std::vector<CandidateBundle> ftCands{ftCand};

                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{ID_CAP, {CAP_X, 0}}, {ID_FTANK, {FTANK_X, 1}}};
                if (withOverrun)
                {
                    in.unitLinks.push_back({ID_ET0, {ETANK_X, 0}});
                    in.unitLinks.push_back({ID_ET1, {ETANK_X, 1}});
                    in.unitLinks.push_back({ID_ET2, {ETANK_X, 2}});
                }
                in.actors = {{0, ID_CAP, capCands}, {1, ID_FTANK, ftCands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_CAP, capCands[0]));
                tp.claimDestination(a0, {CAP_X, 0});
                const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_FTANK, ftCands[0]));
                tp.claimDestination(a1, {FTANK_X, 1});
                const std::vector<MasterActorSelection> sel{
                    {ID_CAP, a0, 0, MasterActorRole::Mutable, 0},
                    {ID_FTANK, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                };
                const auto ord = tp.executionOrder().order;
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = static_cast<std::uint64_t>(SESS_OB + sessOff), .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                });
                if (!built.problem)
                    return 0;
                const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = OB_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                    .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                    .rowX = CAP_X, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                    .columns = {{CITY_X, INF_COST, OwnerSign::Neutral}},
                });
                const ReplyBoard board{.width = OB_W, .height = OB_H, .combat = locPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                loc.workLeft = &work;
                UnifiedTeamEvaluator eval(*built.problem, know, field, noProps, loc, board, 1, work, dummyHq, dummySlots);
                const UnifiedTeamScore sc = eval.evaluate(std::array<int, 2>{0, 0});
                expect(sc.valid, "Phase D 14b stock overrun: evaluate succeeds");
                ReplyPassEvaluation rp;
                rp.actors = {
                    ReplyPassActor{.actorSlot = 0, .candidateIndex = 0, .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = UNIT_HP_STEPS},
                    ReplyPassActor{.actorSlot = 1, .candidateIndex = 0, .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = UNIT_HP_STEPS},
                };
                const auto blocked = eval.testComputeBlockedStockNodes(rp);
                return blocked.empty() ? 0 : blocked.front();
            };

            const std::uint8_t blockedWithSurplus = runStockOverrunCase(true, 0);
            const std::uint8_t blockedWithoutSurplus = runStockOverrunCase(false, 1);
            expect(blockedWithSurplus == 1 && blockedWithoutSurplus == 0,
                   "Phase D 14b: uncovered enemy combat surplus blocks overrun neutral stock node");

            // (b) Multi-turn own-property overrun risk is positive under uncovered enemy surplus and zero without it.
            const auto runOwnPropOverrunCase = [&](bool withOverrun, int sessOff) -> MilliFunds {
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = OB_W;
                loc.height = OB_H;
                loc.grids = {openGrid};

                CombatPawn pFt = makePawn(ID_FTANK, {FTANK_X, 1}, TANK_MOVE, TANK_COST, false);
                CombatPawn pEcap = makePawn(ID_ECAP, {ECAP_X, 1}, CAP_MOVE, INF_COST, true);
                pEcap.capper = true;
                loc.units = {pFt, pEcap};
                KnownUnit kFt = makeKnownUnit({FTANK_X, 1}, 0, TANK_MOVE, 1, 1, true, true);
                KnownUnit kEcap = makeKnownUnit({ECAP_X, 1}, 1, CAP_MOVE, 1, 1, true, true);
                kEcap.canCapture = true;
                kEcap.captureRate = UNIT_HP_STEPS;
                std::vector<KnownUnit> knownUnits = {kFt, kEcap};
                if (withOverrun)
                {
                    loc.units.push_back(makePawn(ID_ET0, {ETANK_X, 0}, TANK_MOVE, TANK_COST, true));
                    loc.units.push_back(makePawn(ID_ET1, {ETANK_X, 1}, TANK_MOVE, TANK_COST, true));
                    loc.units.push_back(makePawn(ID_ET2, {ETANK_X, 2}, TANK_MOVE, TANK_COST, true));
                    knownUnits.push_back(makeKnownUnit({ETANK_X, 0}, 1, TANK_MOVE, 1, 1, true, true));
                    knownUnits.push_back(makeKnownUnit({ETANK_X, 1}, 1, TANK_MOVE, 1, 1, true, true));
                    knownUnits.push_back(makeKnownUnit({ETANK_X, 2}, 1, TANK_MOVE, 1, 1, true, true));
                }
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [&](int att, int def, int dist) -> double {
                    if (att == def || dist != 1)
                        return 0.0;
                    if (att == 1)
                        return INF_VS_TANK;
                    if (def == 1)
                        return TANK_VS_INF;
                    return TANK_VS_TANK;
                };
                loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };

                PropertyFacts ownCity;
                ownCity.buildingIndex = 0;
                ownCity.x = OWN_PROP_X;
                ownCity.y = 1;
                ownCity.buildingId = QStringLiteral("TOWN");
                ownCity.ownerId = 0;
                ownCity.visible = true;
                ownCity.baseIncome = RAW_TOWN_INC;
                ownCity.incomePerTurn = RAW_TOWN_INC;
                ownCity.rawIncomePerTurn = RAW_TOWN_INC;
                ownCity.capturable = true;
                const std::vector<PropertyFacts> props = {ownCity};

                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(OB_W, OB_H, knownUnits);
                CandidateBundle ftCand = makePosBundle(0, {FTANK_X, 1}, {FTANK_X, 1}, TANK_COST, FULL_HP);
                std::vector<CandidateBundle> ftCands{ftCand};

                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{ID_FTANK, {FTANK_X, 1}}, {ID_ECAP, {ECAP_X, 1}}};
                if (withOverrun)
                {
                    in.unitLinks.push_back({ID_ET0, {ETANK_X, 0}});
                    in.unitLinks.push_back({ID_ET1, {ETANK_X, 1}});
                    in.unitLinks.push_back({ID_ET2, {ETANK_X, 2}});
                }
                in.actors = {{0, ID_FTANK, ftCands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_FTANK, ftCands[0]));
                tp.claimDestination(a0, {FTANK_X, 1});
                const std::vector<MasterActorSelection> sel{{ID_FTANK, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
                const auto ord = tp.executionOrder().order;
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = static_cast<std::uint64_t>(SESS_OB + sessOff), .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                });
                if (!built.problem)
                    return -1;
                const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = OB_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                    .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                    .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                });
                const ReplyBoard board{.width = OB_W, .height = OB_H, .combat = locPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                loc.workLeft = &work;
                UnifiedTeamEvaluator eval(*built.problem, know, field, props, loc, board, 1, work, dummyHq, dummySlots);
                const UnifiedTeamScore sc = eval.evaluate(std::array<int, 1>{0});
                expect(sc.valid, "Phase D 14b own-prop overrun: evaluate succeeds");
                ReplyPassEvaluation rp;
                rp.actors = {
                    ReplyPassActor{.actorSlot = 0, .candidateIndex = 0, .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = UNIT_HP_STEPS},
                };
                return eval.testOwnPropertyCaptureRisk(rp).second;
            };

            constexpr int SESS_OFF_PROP_ON = 2;
            constexpr int SESS_OFF_PROP_OFF = 3;
            const MilliFunds riskWithSurplus = runOwnPropOverrunCase(true, SESS_OFF_PROP_ON);
            const MilliFunds riskWithoutSurplus = runOwnPropOverrunCase(false, SESS_OFF_PROP_OFF);
            expect(riskWithSurplus > 0 && riskWithoutSurplus == 0,
                   "Phase D 14b: escorted multi-turn own-property overrun risk is positive under surplus and zero without");

            // (c) Day 9 #250 parity: healthy cp==0 capper strictly beats wounded cp==0 capper in postReplyStock.
            {
                constexpr int SESS_OFF_CAP = 4;
                constexpr TilePoint CAP_SAFE{CAP_X, 0};
                constexpr TilePoint CAP_EXPOSED{CAP_X + 1, 0};
                constexpr TilePoint EINF_POS{CAP_X + 2, 0};
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = OB_W;
                loc.height = OB_H;
                loc.grids = {openGrid};

                CombatPawn pCap = makePawn(ID_CAP, CAP_SAFE, CAP_MOVE, INF_COST, false);
                pCap.capper = true;
                CombatPawn pEinf = makePawn(ID_ECAP, EINF_POS, CAP_MOVE, INF_COST, true);
                loc.units = {pCap, pEinf};
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [&](int att, int def, int dist) -> double {
                    return (att != def && dist == 1) ? INF_VS_INF : 0.0;
                };
                loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };

                KnownUnit kCap = makeKnownUnit(CAP_SAFE, 0, CAP_MOVE, 1, 1, true, true);
                kCap.canCapture = true;
                kCap.captureRate = UNIT_HP_STEPS;
                KnownUnit kEinf = makeKnownUnit(EINF_POS, 1, CAP_MOVE, 1, 1, true, true);
                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(OB_W, OB_H, {kCap, kEinf});
                const std::vector<PropertyFacts> noProps;

                CandidateBundle healthyCand = makePosBundle(0, CAP_SAFE, CAP_SAFE, INF_COST, FULL_HP);
                CandidateBundle woundedCand = makePosBundle(0, CAP_SAFE, CAP_EXPOSED, INF_COST, FULL_HP);
                {
                    constexpr double HEAVY_HIT_BASE = 70.0;
                    auto tf = std::make_shared<ReplyTileFacts>();
                    tf->target = CAP_EXPOSED;
                    ReplyShooterFacts sh;
                    sh.slot = 0;
                    sh.shooterIndex = 1;
                    sh.tile = EINF_POS;
                    sh.dayStartHpSteps = UNIT_HP_STEPS;
                    sh.distance = 1;
                    sh.live = true;
                    sh.direct = true;
                    sh.firingTiles = {EINF_POS};
                    sh.cost = INF_COST;
                    tf->shooters.push_back(sh);
                    auto rf = std::make_shared<ReplyFacts>();
                    rf->tile = tf;
                    rf->actorRealHp = FULL_HP;
                    rf->shots.push_back(ReplyShotBase{HEAVY_HIT_BASE, HEAVY_HIT_BASE, NO_COUNTER});
                    woundedCand.replyFacts = rf;
                }
                std::vector<CandidateBundle> capCands{healthyCand, woundedCand};

                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{ID_CAP, CAP_SAFE}, {ID_ECAP, EINF_POS}};
                in.actors = {{0, ID_CAP, capCands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_CAP, capCands[0]));
                tp.claimDestination(a0, CAP_SAFE);
                const std::vector<MasterActorSelection> sel{{ID_CAP, a0, 0, MasterActorRole::Mutable, 0}};
                const auto ord = tp.executionOrder().order;
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = SESS_OB + SESS_OFF_CAP, .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                });
                expect(built.problem.has_value(), "Phase D 14b wounded capper: buildMasterAssignmentProblem succeeds");
                if (built.problem)
                {
                    const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                        .width = OB_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                        .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                        .rowX = CAP_X, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                        .columns = {{CITY_X, INF_COST, OwnerSign::Neutral}},
                    });
                    const ReplyBoard board{.width = OB_W, .height = OB_H, .combat = locPtr};
                    std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                    loc.workLeft = &work;
                    UnifiedTeamEvaluator eval(*built.problem, know, field, noProps, loc, board, 1, work, dummyHq, dummySlots);
                    const UnifiedTeamScore scHealthy = eval.evaluate(std::array<int, 1>{0});
                    const UnifiedTeamScore scWounded = eval.evaluate(std::array<int, 1>{1});
                    expect(scHealthy.valid && scWounded.valid &&
                               scHealthy.worstEconomicValue > scWounded.worstEconomicValue &&
                               scHealthy.strictlyBetterThan(scWounded),
                           "Phase D 14b Day 9 #250 parity: healthy cp==0 capper strictly beats wounded cp==0 capper");
                }
            }
        }

        // 14h. Hybrid direct/indirect tactical parity (#253): Anti-Tank distance-1 counter + stationary range-2 F1, and Battleship ranged counter-fire.
        {
            constexpr int HY_W = 14;
            constexpr int HY_H = 5;
            constexpr int ROW_Y = 2;
            constexpr int SESS_HY = 9450;
            constexpr int ID_AT = 44201;
            constexpr int ID_EBLK = 44202;
            constexpr int ID_EATT = 44203;
            constexpr int ID_RKT = 44204;
            constexpr int ID_BB = 44205;
            constexpr int AT_MOVE = 4;
            constexpr int AT_MAX_R = 3;
            constexpr int BB_MIN_R = 3;
            constexpr int BB_MAX_R = 5;
            constexpr int BB_MOVE = 5;
            constexpr MilliFunds AT_COST = 11'000'000;
            constexpr MilliFunds RKT_COST = 15'000'000;
            constexpr MilliFunds BB_COST = 28'000'000;
            constexpr double AT_VS_TANK = 75.0;
            constexpr double TANK_VS_AT = 55.0;
            constexpr double RKT_VS_BB = 55.0;
            constexpr double BB_VS_RKT = 85.0;
            constexpr TilePoint AT_POS{4, ROW_Y};
            constexpr TilePoint EBLK_POS{5, ROW_Y};
            constexpr TilePoint EATT_POS{7, ROW_Y};
            constexpr TilePoint RKT_POS{5, ROW_Y};
            constexpr TilePoint BB_POS{9, ROW_Y};

            MobilityCostGrid openGrid(HY_W, HY_H);
            for (int y = 0; y < HY_H; ++y)
                for (int x = 0; x < HY_W; ++x)
                    openGrid.setTileCost(x, y, 1);

            // (a) Anti-Tank (minRange=1, maxRange=3, canMoveAndFire=false) gets distance-1 counterattack credit in vacate retaliation.
            const auto runVacateHybrid = [&](int minR, int sessOff) -> MilliFunds {
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = HY_W;
                loc.height = HY_H;
                loc.grids = {openGrid};
                loc.units = {
                    makePawn(ID_AT, AT_POS, AT_MOVE, AT_COST, false),
                    makePawn(ID_EBLK, EBLK_POS, TANK_MOVE, TANK_COST, true),
                    makePawn(ID_EATT, EATT_POS, TANK_MOVE, TANK_COST, true),
                };
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [&](int att, int def, int dist) -> double {
                    if (att == def)
                        return 0.0;
                    if (att == 0)
                        return (dist >= minR && dist <= AT_MAX_R) ? AT_VS_TANK : 0.0;
                    return dist == 1 ? TANK_VS_AT : 0.0;
                };
                loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };

                KnownUnit kAt = makeKnownUnit(AT_POS, 0, AT_MOVE, minR, AT_MAX_R, true, false);
                KnownUnit kBlk = makeKnownUnit(EBLK_POS, 1, TANK_MOVE, 1, 1, true, true);
                KnownUnit kAtt = makeKnownUnit(EATT_POS, 1, TANK_MOVE, 1, 1, true, true);
                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(HY_W, HY_H, {kAt, kBlk, kAtt});
                const std::vector<PropertyFacts> noProps;

                CandidateBundle atCand = makePosBundle(0, AT_POS, AT_POS, AT_COST, FULL_HP);
                std::vector<CandidateBundle> atCands{atCand};
                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{ID_AT, AT_POS}, {ID_EBLK, EBLK_POS}, {ID_EATT, EATT_POS}};
                in.actors = {{0, ID_AT, atCands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_AT, atCands[0]));
                tp.claimDestination(a0, AT_POS);
                const std::vector<MasterActorSelection> sel{{ID_AT, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
                const auto ord = tp.executionOrder().order;
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = static_cast<std::uint64_t>(SESS_HY + sessOff), .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                });
                if (!built.problem)
                    return -1;
                const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = HY_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                    .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                    .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                });
                const ReplyBoard board{.width = HY_W, .height = HY_H, .combat = locPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                loc.workLeft = &work;
                UnifiedTeamEvaluator eval(*built.problem, know, field, noProps, loc, board, 1, work, dummyHq, dummySlots);
                ReplyPassEvaluation rp;
                rp.actors = {
                    ReplyPassActor{.actorSlot = 0, .candidateIndex = 0, .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = UNIT_HP_STEPS},
                };
                return eval.testVacateRetaliationLoss(rp);
            };

            const MilliFunds vacateLossAt = runVacateHybrid(1, 0);
            const MilliFunds vacateLossArt = runVacateHybrid(ARTY_MIN_R, 1);
            expect(vacateLossAt >= 0 && vacateLossAt < vacateLossArt,
                   "Phase D 14h_tactical: Anti-Tank (minRange=1, canMoveAndFire=false) receives distance-1 counterattack credit in vacate retaliation");

            // (b) Battleship (minRange=3, maxRange=5, canMoveAndFire=true, canCounterOnRangeAttacks=true) counters ranged F1 retaliation at dist 4.
            const auto runF1HybridBb = [&](bool bbCountersRanged, int sessOff) -> MilliFunds {
                auto locPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & loc = *locPtr;
                loc.width = HY_W;
                loc.height = HY_H;
                loc.grids = {openGrid};
                loc.units = {
                    makePawn(ID_RKT, RKT_POS, ARTY_MOVE, RKT_COST, false),
                    makePawn(ID_BB, BB_POS, BB_MOVE, BB_COST, true),
                };
                loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc.weapon = [&](int att, int def, int dist) -> double {
                    if (att == def || dist < BB_MIN_R || dist > BB_MAX_R)
                        return 0.0;
                    return att == 0 ? RKT_VS_BB : BB_VS_RKT;
                };
                loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };

                KnownUnit kRkt = makeKnownUnit(RKT_POS, 0, ARTY_MOVE, BB_MIN_R, BB_MAX_R, true, false);
                KnownUnit kBb = makeKnownUnit(BB_POS, 1, BB_MOVE, BB_MIN_R, BB_MAX_R, true, true);
                kBb.canCounterOnRangeAttacks = bbCountersRanged;
                const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(HY_W, HY_H, {kRkt, kBb});
                const std::vector<PropertyFacts> noProps;

                CandidateBundle rktCand = makePosBundle(0, RKT_POS, RKT_POS, RKT_COST, FULL_HP);
                std::vector<CandidateBundle> rktCands{rktCand};
                AssignmentInput in;
                in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                in.unitLinks = {{ID_RKT, RKT_POS}, {ID_BB, BB_POS}};
                in.actors = {{0, ID_RKT, rktCands}};
                TurnPlan tp;
                const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_RKT, rktCands[0]));
                tp.claimDestination(a0, RKT_POS);
                const std::vector<MasterActorSelection> sel{{ID_RKT, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
                const auto ord = tp.executionOrder().order;
                const auto built = buildMasterAssignmentProblem(in, {
                    .sessionIdentity = static_cast<std::uint64_t>(SESS_HY + sessOff), .selections = sel,
                    .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
                });
                if (!built.problem)
                    return -1;
                const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = HY_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                    .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                    .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                });
                const ReplyBoard board{.width = HY_W, .height = HY_H, .combat = locPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                loc.workLeft = &work;
                UnifiedTeamEvaluator eval(*built.problem, know, field, noProps, loc, board, 1, work, dummyHq, dummySlots);
                ReplyPassEvaluation rp;
                rp.actors = {
                    ReplyPassActor{.actorSlot = 0, .candidateIndex = 0, .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = UNIT_HP_STEPS},
                };
                ReplyPassShot shot;
                shot.shooterIndex = 1;
                shot.firingTile = BB_POS;
                shot.targetCapital = BB_COST;
                shot.counterCapital = 0;
                rp.shots.push_back(shot);
                return eval.testF1RetaliationResult(rp).total;
            };

            constexpr int SESS_OFF_BB_CTR = 2;
            constexpr int SESS_OFF_BB_NOCTR = 3;
            const MilliFunds f1VsHybridBb = runF1HybridBb(true, SESS_OFF_BB_CTR);
            const MilliFunds f1VsNoCtrBb = runF1HybridBb(false, SESS_OFF_BB_NOCTR);
            expect(f1VsHybridBb >= 0 && f1VsNoCtrBb > 0 && f1VsHybridBb < f1VsNoCtrBb,
                   "Phase D 14h_tactical: Battleship ranged counter-fire reduces Rocket F1 retaliation net profit");
        }

        // 14d-1 (#273): Exact Section 3 tLoad turn physics + embark-vacate-and-dock pair pass breaks Port deadlock.
        {
            constexpr int PD_W = 10;
            constexpr int PD_H = 3;
            constexpr int SESS_PD = 9450;
            constexpr int ID_TR = 45001;
            constexpr int ID_TANK = 45002;
            constexpr int ID_E = 45003;
            constexpr int TR_MOVE = 6;
            constexpr MilliFunds LANDER_COST = 12'000'000;
            constexpr TilePoint TR_START{2, 1};
            constexpr TilePoint PORT_TILE{1, 1};
            constexpr TilePoint TANK_VACATE{0, 1};
            constexpr TilePoint ENEMY_ISLAND_POS{7, 1};
            constexpr int SEA_START_X = 2;
            constexpr int ISLAND_B_START_X = 6;

            MobilityCostGrid landGrid(PD_W, PD_H);
            MobilityCostGrid seaGrid(PD_W, PD_H);
            for (int y = 0; y < PD_H; ++y)
            {
                for (int x = 0; x < PD_W; ++x)
                {
                    const bool onLand = x < SEA_START_X || x >= ISLAND_B_START_X;
                    const bool onSea = (x >= SEA_START_X && x <= ISLAND_B_START_X) ||
                        (x == PORT_TILE.x && y == PORT_TILE.y);
                    landGrid.setTileCost(x, y, onLand ? 1 : IMPASSABLE_COST);
                    seaGrid.setTileCost(x, y, onSea ? 1 : IMPASSABLE_COST);
                }
            }

            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & loc = *locPtr;
            loc.width = PD_W;
            loc.height = PD_H;
            loc.grids = {landGrid, seaGrid};

            CombatPawn pTr = makePawn(ID_TR, TR_START, TR_MOVE, LANDER_COST, false);
            pTr.grid = 1;
            pTr.travelGrid = 1;
            pTr.hasNativeWeapon = false;
            pTr.loadingPlace = 2;
            pTr.transportCapacity = true;
            pTr.compatiblePassengerKis = {1};

            CombatPawn pTank = makePawn(ID_TANK, PORT_TILE, TANK_MOVE, TANK_COST, false);
            pTank.grid = 0;
            pTank.travelGrid = 0;
            pTank.hasNativeWeapon = true;

            CombatPawn pE = makePawn(ID_E, ENEMY_ISLAND_POS, TANK_MOVE, TANK_COST, true);
            pE.grid = 0;
            pE.travelGrid = 0;
            pE.hasNativeWeapon = true;
            loc.units = {pTr, pTank, pE};
            loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
            loc.weapon = [](int atk, int def, int dist) -> double {
                if (dist != 1 || atk == def)
                    return 0.0;
                if ((atk == 1 && def == 2) || (atk == 2 && def == 1))
                    return TANK_VS_TANK;
                return 0.0;
            };
            loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };

            const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(PD_W, PD_H, {
                makeKnownUnit(TR_START, 0, TR_MOVE, 0, 0, false, false),
                makeKnownUnit(PORT_TILE, 0, TANK_MOVE, 1, 1, true, true),
                makeKnownUnit(ENEMY_ISLAND_POS, 1, TANK_MOVE, 1, 1, true, true),
            });

            std::vector<CandidateBundle> trCands{
                makePosBundle(0, TR_START, TR_START, LANDER_COST, FULL_HP),
                makePosBundle(0, TR_START, PORT_TILE, LANDER_COST, FULL_HP),
            };
            std::vector<CandidateBundle> tankCands{
                makePosBundle(1, PORT_TILE, PORT_TILE, TANK_COST, FULL_HP),
                makePosBundle(1, PORT_TILE, TANK_VACATE, TANK_COST, FULL_HP),
            };
            AssignmentInput in;
            in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            in.unitLinks = {{ID_TR, TR_START}, {ID_TANK, PORT_TILE}, {ID_E, ENEMY_ISLAND_POS}};
            in.actors = {{0, ID_TR, trCands}, {1, ID_TANK, tankCands}};
            TurnPlan tp;
            const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_TR, trCands[0]));
            tp.claimDestination(a0, TR_START);
            const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_TANK, tankCands[0]));
            tp.claimDestination(a1, PORT_TILE);
            const std::vector<MasterActorSelection> sel{
                {ID_TR, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {ID_TANK, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
            };
            const auto ord = tp.executionOrder().order;
            const auto built = buildMasterAssignmentProblem(in, {
                .sessionIdentity = SESS_PD, .selections = sel,
                .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
            });
            expect(built.problem.has_value(), "Phase D 14d-1: Port deadlock problem builds");
            if (built.problem)
            {
                const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = PD_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                    .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                    .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                });
                const ReplyBoard board{.width = PD_W, .height = PD_H, .combat = locPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                loc.workLeft = &work;
                UnifiedTeamEvaluator eval(*built.problem, know, field, {}, loc, board, 1, work, dummyHq, dummySlots);
                const auto scDeadlock = eval.evaluate(std::array<int, 2>{0, 0});
                const auto scDocked = eval.evaluate(std::array<int, 2>{1, 1});
                expect(scDeadlock.valid && scDocked.valid &&
                           scDocked.transportValue > scDeadlock.transportValue &&
                           scDocked.strictlyBetterThan(scDeadlock),
                       "Phase D 14d-1 (#273): docked transport + vacated passenger (tLoad=1) strictly beats deadlocked (tLoad=2)");
                std::int64_t searchWork = UNIFIED_SEARCH_WORK_BUDGET;
                loc.workLeft = &searchWork;
                const std::vector<int> start{0, 0};
                const std::vector<int> emptyFixed;
                const auto res = optimizeUnifiedTeam(
                    *built.problem, know, field, {}, loc, board, start, emptyFixed, 1, searchWork, dummyHq, dummySlots, allowAll);
                expect(res.bestScore.valid && res.bestTeam.size() == 2 &&
                           res.bestTeam[0] == 1 && res.bestTeam[1] == 1,
                       "Phase D 14d-1 (#273): embark-vacate-and-dock pair pass breaks Port deadlock");
            }
        }

        // 14d-2 (#276): Same-turn ACTION_LOAD + immediate ACTION_UNLOAD back onto origin earns zero ferry credit and is pruned.
        {
            constexpr int NP_W = 10;
            constexpr int NP_H = 3;
            constexpr int SESS_NP = 9451;
            constexpr int ID_TR = 45101;
            constexpr int ID_TANK = 45102;
            constexpr int ID_E = 45103;
            constexpr int TR_MOVE = 6;
            constexpr MilliFunds LANDER_COST = 12'000'000;
            constexpr TilePoint PORT_TILE{1, 1};
            constexpr TilePoint TANK_ORIG{0, 1};
            constexpr TilePoint SAIL_TILE{4, 1};
            constexpr TilePoint ENEMY_ISLAND_POS{8, 1};
            constexpr int SEA_START_X = 2;
            constexpr int ISLAND_B_START_X = 7;

            MobilityCostGrid landGrid(NP_W, NP_H);
            MobilityCostGrid seaGrid(NP_W, NP_H);
            for (int y = 0; y < NP_H; ++y)
            {
                for (int x = 0; x < NP_W; ++x)
                {
                    const bool onLand = x < SEA_START_X || x >= ISLAND_B_START_X;
                    const bool onSea = x >= PORT_TILE.x && x <= ISLAND_B_START_X;
                    landGrid.setTileCost(x, y, onLand ? 1 : IMPASSABLE_COST);
                    seaGrid.setTileCost(x, y, onSea ? 1 : IMPASSABLE_COST);
                }
            }

            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & loc = *locPtr;
            loc.width = NP_W;
            loc.height = NP_H;
            loc.grids = {landGrid, seaGrid};

            CombatPawn pTr = makePawn(ID_TR, PORT_TILE, TR_MOVE, LANDER_COST, false);
            pTr.grid = 1;
            pTr.travelGrid = 1;
            pTr.hasNativeWeapon = false;
            pTr.loadingPlace = 2;
            pTr.transportCapacity = true;
            pTr.compatiblePassengerKis = {1};

            CombatPawn pTank = makePawn(ID_TANK, TANK_ORIG, TANK_MOVE, TANK_COST, false);
            pTank.grid = 0;
            pTank.travelGrid = 0;
            pTank.hasNativeWeapon = true;

            CombatPawn pE = makePawn(ID_E, ENEMY_ISLAND_POS, TANK_MOVE, TANK_COST, true);
            pE.grid = 0;
            pE.travelGrid = 0;
            pE.hasNativeWeapon = true;
            loc.units = {pTr, pTank, pE};
            loc.defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
            loc.weapon = [](int atk, int def, int dist) -> double {
                if (dist != 1 || atk == def)
                    return 0.0;
                if ((atk == 1 && def == 2) || (atk == 2 && def == 1))
                    return TANK_VS_TANK;
                return 0.0;
            };
            loc.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };

            const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(NP_W, NP_H, {
                makeKnownUnit(PORT_TILE, 0, TR_MOVE, 0, 0, false, false),
                makeKnownUnit(TANK_ORIG, 0, TANK_MOVE, 1, 1, true, true),
                makeKnownUnit(ENEMY_ISLAND_POS, 1, TANK_MOVE, 1, 1, true, true),
            });

            CandidateBundle trWait = makePosBundle(0, PORT_TILE, PORT_TILE, LANDER_COST, FULL_HP);
            CandidateBundle trSail = makePosBundle(0, PORT_TILE, SAIL_TILE, LANDER_COST, FULL_HP);
            CandidateBundle trNoopUnload = makePosBundle(0, PORT_TILE, PORT_TILE, LANDER_COST, FULL_HP);
            {
                ServiceFacts sf;
                sf.serviceKind = ServiceActionKind::Unload;
                sf.cargoKnowledgeIndex = 1;
                sf.partnerUnitId = 1;
                sf.unloadTile = TANK_ORIG;
                sf.cargoSlot = 0;
                trNoopUnload.bundle.components.push_back(serviceComponent(sf));
            }
            CandidateBundle tankWait = makePosBundle(1, TANK_ORIG, TANK_ORIG, TANK_COST, FULL_HP);
            CandidateBundle tankLoad = makePosBundle(1, TANK_ORIG, PORT_TILE, TANK_COST, FULL_HP);
            {
                ServiceFacts sf;
                sf.partnerUnitId = 0;
                sf.serviceKind = ServiceActionKind::Load;
                sf.transportSlotsAvailable = 2;
                tankLoad.bundle.components.push_back(serviceComponent(sf));
            }
            std::vector<CandidateBundle> trCands{trWait, trSail, trNoopUnload};
            std::vector<CandidateBundle> tankCands{tankWait, tankLoad};
            AssignmentInput in;
            in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            in.unitLinks = {{ID_TR, PORT_TILE}, {ID_TANK, TANK_ORIG}, {ID_E, ENEMY_ISLAND_POS}};
            in.actors = {{0, ID_TR, trCands}, {1, ID_TANK, tankCands}};
            TurnPlan tp;
            const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_TR, trCands[0]));
            tp.claimDestination(a0, PORT_TILE);
            const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_TANK, tankCands[0]));
            tp.claimDestination(a1, TANK_ORIG);
            const std::vector<MasterActorSelection> sel{
                {ID_TR, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {ID_TANK, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
            };
            const auto ord = tp.executionOrder().order;
            const auto built = buildMasterAssignmentProblem(in, {
                .sessionIdentity = SESS_NP, .selections = sel,
                .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
            });
            expect(built.problem.has_value(), "Phase D 14d-2: Same-turn LOAD+UNLOAD problem builds");
            if (built.problem)
            {
                const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = NP_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                    .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                    .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                });
                const ReplyBoard board{.width = NP_W, .height = NP_H, .combat = locPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                loc.workLeft = &work;
                UnifiedTeamEvaluator eval(*built.problem, know, field, {}, loc, board, 1, work, dummyHq, dummySlots);
                const auto scNoop = eval.evaluate(std::array<int, 2>{2, 1});
                const auto scSail = eval.evaluate(std::array<int, 2>{1, 1});
                expect(scNoop.valid && scSail.valid &&
                           scNoop.transportValue <= 0 &&
                           scSail.transportValue > 0 &&
                           scSail.strictlyBetterThan(scNoop),
                       "Phase D 14d-2 (#276): same-turn LOAD+UNLOAD onto origin earns zero transport credit and loses to sailing loaded");
            }
        }
    }
}
