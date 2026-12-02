#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O0,no-var-tracking,no-var-tracking-assignments")
#endif
#include "tests/coordinator_ai/unifiedteamvalue_common.h"

namespace UnifiedTeamValueTests
{
    void runShard09(ExpectFn expect)
    {
        constexpr int CAP_MOVE_PTS = 3;
                                // v4.20 mirrored 3-unit enemy wallbreak test (up to 3 clear adjacent spaces kill our 10 HP screen, 4th enemy smashes Artillery behind).
                                {
                                    constexpr int WB_W = 10;
                                    constexpr int WB_H = 8;
                                    constexpr int WB_MOVE = 6;
                                    constexpr int WB_ARTY_MAX_R = 3;
                                    constexpr int WB_SESS = 995;
                                    constexpr int ID_OUR_SCREEN = 9950;
                                    constexpr int ID_OUR_ARTY = 9951;
                                    constexpr int ID_EN_K1 = 9952;
                                    constexpr int ID_EN_K2 = 9953;
                                    constexpr int ID_EN_K3 = 9954;
                                    constexpr int ID_EN_BREAKER = 9955;
                                    constexpr MilliFunds WB_SCREEN_COST = 7'000'000;
                                    constexpr MilliFunds WB_ARTY_COST = 15'000'000;
                                    constexpr MilliFunds WB_KILLER_COST = 7'000'000;
                                    constexpr MilliFunds WB_BREAKER_COST = 16'000'000;
                                    constexpr double WB_KILLER_DMG = 40.0;
                                    constexpr double WB_BREAKER_DMG = 105.0;
                                    constexpr double WB_COUNTER_DMG = 10.0;
                                    constexpr TilePoint POS_SCREEN{4, 3};
                                    constexpr TilePoint POS_ARTY{4, 4};
                                    constexpr TilePoint POS_K1{2, 2};
                                    constexpr TilePoint POS_K2{6, 2};
                                    constexpr TilePoint POS_K3{4, 1};
                                    constexpr TilePoint POS_BREAKER{4, 0};

                                    MobilityCostGrid wbGrid(WB_W, WB_H);
                                    for (int y = 0; y < WB_H; ++y)
                                        for (int x = 0; x < WB_W; ++x)
                                            wbGrid.setTileCost(x, y, 1);
                                    auto wbPtr = std::make_shared<CombatTerrain>();
                                    CombatTerrain & wbLoc = *wbPtr;
                                    wbLoc.width = WB_W;
                                    wbLoc.height = WB_H;
                                    wbLoc.grids.push_back(wbGrid);
                                    auto mkWbPawn = [](int uid, TilePoint t, int mv, MilliFunds cost, bool enemy) {
                                        CombatPawn p;
                                        p.present = true;
                                        p.enemy = enemy;
                                        p.grid = 0;
                                        p.travelGrid = 0;
                                        p.movement = mv;
                                        p.tile = t;
                                        p.engineUnitId = uid;
                                        p.replacementCost = cost;
                                        p.realHp = static_cast<double>(UNIT_HP_STEPS);
                                        return p;
                                    };
                                    wbLoc.units = {
                                        mkWbPawn(ID_OUR_SCREEN, POS_SCREEN, WB_MOVE, WB_SCREEN_COST, false),
                                        mkWbPawn(ID_OUR_ARTY, POS_ARTY, 0, WB_ARTY_COST, false),
                                        mkWbPawn(ID_EN_K1, POS_K1, WB_MOVE, WB_KILLER_COST, true),
                                        mkWbPawn(ID_EN_K2, POS_K2, WB_MOVE, WB_KILLER_COST, true),
                                        mkWbPawn(ID_EN_K3, POS_K3, WB_MOVE, WB_KILLER_COST, true),
                                        mkWbPawn(ID_EN_BREAKER, POS_BREAKER, WB_MOVE, WB_BREAKER_COST, true),
                                    };
                                    wbLoc.weapon = [](int att, int def, int dist) -> double {
                                        if (att == 1 && (def >= 2 && def <= 5) && dist >= 2 && dist <= WB_ARTY_MAX_R)
                                            return WB_KILLER_DMG;
                                        if (dist != 1) return 0.0;
                                        if ((att == 2 || att == 3 || att == 4) && def == 0) return WB_KILLER_DMG;
                                        if (att == 5 && def == 1) return WB_BREAKER_DMG;
                                        if (att == 0 && (def == 2 || def == 3 || def == 4)) return WB_COUNTER_DMG;
                                        return 0.0;
                                    };
                                    const BattlefieldKnowledge wbKnowledge = BattlefieldKnowledge::forTest(WB_W, WB_H, {
                                        makeKnown(POS_SCREEN, 0, WB_MOVE, 1, 1, true, true, false),
                                        makeKnown(POS_ARTY, 0, 0, 2, WB_ARTY_MAX_R, true, false, false),
                                        makeKnown(POS_K1, 1, WB_MOVE, 1, 1, true, true, false),
                                        makeKnown(POS_K2, 1, WB_MOVE, 1, 1, true, true, false),
                                        makeKnown(POS_K3, 1, WB_MOVE, 1, 1, true, true, false),
                                        makeKnown(POS_BREAKER, 1, WB_MOVE, 1, 1, true, true, false),
                                    });
                                    auto mkWbWait = [](int uid, TilePoint t, MilliFunds cost) {
                                        CandidateBundle b;
                                        b.bundle.unitId = uid;
                                        b.bundle.origin = t;
                                        b.bundle.destination = t;
                                        b.bundle.path = {t};
                                        b.valuation.valid = true;
                                        b.actor.hpSteps = UNIT_HP_STEPS;
                                        b.actor.replacementCost = cost;
                                        auto tf = std::make_shared<ReplyTileFacts>();
                                        tf->target = t;
                                        auto rf = std::make_shared<ReplyFacts>();
                                        rf->tile = tf;
                                        rf->actorRealHp = static_cast<double>(UNIT_HP_STEPS);
                                        b.replyFacts = rf;
                                        return b;
                                    };
                                    AssignmentInput wbIn;
                                    wbIn.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                                    wbIn.unitLinks = {
                                        {ID_OUR_SCREEN, POS_SCREEN}, {ID_OUR_ARTY, POS_ARTY},
                                        {ID_EN_K1, POS_K1}, {ID_EN_K2, POS_K2}, {ID_EN_K3, POS_K3}, {ID_EN_BREAKER, POS_BREAKER},
                                    };
                                    const CandidateBundle bScreen = mkWbWait(0, POS_SCREEN, WB_SCREEN_COST);
                                    const CandidateBundle bArty = mkWbWait(1, POS_ARTY, WB_ARTY_COST);
                                    wbIn.actors = {
                                        {0, ID_OUR_SCREEN, {bScreen}},
                                        {1, ID_OUR_ARTY, {bArty}},
                                    };
                                    TurnPlan wbPlan;
                                    const auto a0 = wbPlan.addAction(plannedActionFrom(wbIn.actionIds, wbIn.unitLinks, ID_OUR_SCREEN, bScreen));
                                    wbPlan.claimDestination(a0, POS_SCREEN);
                                    const auto a1 = wbPlan.addAction(plannedActionFrom(wbIn.actionIds, wbIn.unitLinks, ID_OUR_ARTY, bArty));
                                    wbPlan.claimDestination(a1, POS_ARTY);
                                    const auto wbOrd = wbPlan.executionOrder().order;
                                    const std::vector<MasterActorSelection> wbSel{
                                        {ID_OUR_SCREEN, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                                        {ID_OUR_ARTY, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                                    };
                                    const auto wbBuilt = buildMasterAssignmentProblem(wbIn, {
                                        .sessionIdentity = WB_SESS, .selections = wbSel, .pIncumbentPlan = &wbPlan, .incumbentExecutionOrder = wbOrd});
                                    PropertyStockField wbField = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                                        .width = WB_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON, .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS,
                                        .movementPoints = CAP_MOVE_PTS, .rowX = 0, .carried = 0,
                                        .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                                    });
                                    const ReplyBoard wbBoard{.width = WB_W, .height = WB_H, .combat = wbPtr};
                                    std::int64_t wbWork = UNIFIED_SEARCH_WORK_BUDGET;
                                    wbLoc.workLeft = &wbWork;
                                    UnifiedTeamEvaluator wbEval(
                                        *wbBuilt.problem, wbKnowledge, wbField, {}, wbLoc, wbBoard, 1, wbWork,
                                        [](const ReplyPassEvaluation &) {
                                            return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                                                {TerminalClass::Unresolved, 0, 0, 0}};
                                        },
                                        [](const ReplyPassEvaluation &) { return 0; });
                                    ReplyPassEvaluation emptyEv;
                                    emptyEv.actors = {
                                        ReplyPassActor{.actorSlot = 0, .candidateIndex = 0, .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = UNIT_HP_STEPS},
                                        ReplyPassActor{.actorSlot = 1, .candidateIndex = 0, .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = UNIT_HP_STEPS},
                                    };
                                    const MilliFunds mirrorLoss = wbEval.testVacateRetaliationLoss(emptyEv);
                                    expect(mirrorLoss >= WB_ARTY_COST,
                                           "v4.20 mirrored 3-unit enemy wallbreak test: 3 enemy attackers (40% each) break our 10 HP screen from 3 clear spaces so 4th enemy kills Artillery behind");
                                }

                                // v4.20 distant Bomber D_enemy test: backfield Infantry does not prefer corner 4-star mountain over advancing east, and AA does not park at HQ.
                                {
                                    constexpr int DB_W = 30;
                                    constexpr int DB_H = 8;
                                    constexpr int DB_INF_MOVE = 3;
                                    constexpr int DB_FLAK_MOVE = 6;
                                    constexpr int DB_BOMBER_MOVE = 7;
                                    constexpr int DB_SESS = 996;
                                    constexpr int ID_DB_INF = 9960;
                                    constexpr int ID_DB_FLAK = 9961;
                                    constexpr int ID_DB_BOMBER = 9962;
                                    constexpr MilliFunds DB_INF_COST = 1'000'000;
                                    constexpr MilliFunds DB_FLAK_COST = 8'000'000;
                                    constexpr MilliFunds DB_BOMBER_COST = 22'000'000;
                                    constexpr int MOUNTAIN_STARS = 4;
                                    constexpr TilePoint POS_CORNER_MTN{0, 2};
                                    constexpr TilePoint POS_EAST_PLAIN{5, 2};
                                    constexpr TilePoint POS_FLAK_HQ{3, 2};
                                    constexpr TilePoint POS_FLAK_FWD{9, 2};
                                    constexpr TilePoint POS_DISTANT_BOMBER{27, 2};

                                    MobilityCostGrid dbGrid(DB_W, DB_H);
                                    for (int y = 0; y < DB_H; ++y)
                                        for (int x = 0; x < DB_W; ++x)
                                            dbGrid.setTileCost(x, y, 1);
                                    auto dbPtr = std::make_shared<CombatTerrain>();
                                    CombatTerrain & dbLoc = *dbPtr;
                                    dbLoc.width = DB_W;
                                    dbLoc.height = DB_H;
                                    dbLoc.grids.push_back(dbGrid);
                                    dbLoc.defense = [=](int, TilePoint t) -> TerrainDefenseRule {
                                        return t == POS_CORNER_MTN ? TerrainDefenseRule{.stars = MOUNTAIN_STARS} : TerrainDefenseRule{.stars = 1};
                                    };
                                    auto mkDbPawn = [](int uid, TilePoint t, int mv, MilliFunds cost, bool enemy) {
                                        CombatPawn p;
                                        p.present = true;
                                        p.enemy = enemy;
                                        p.grid = 0;
                                        p.travelGrid = 0;
                                        p.movement = mv;
                                        p.tile = t;
                                        p.engineUnitId = uid;
                                        p.replacementCost = cost;
                                        p.realHp = static_cast<double>(UNIT_HP_STEPS);
                                        return p;
                                    };
                                    dbLoc.units = {
                                        mkDbPawn(ID_DB_INF, POS_EAST_PLAIN, DB_INF_MOVE, DB_INF_COST, false),
                                        mkDbPawn(ID_DB_FLAK, POS_FLAK_HQ, DB_FLAK_MOVE, DB_FLAK_COST, false),
                                        mkDbPawn(ID_DB_BOMBER, POS_DISTANT_BOMBER, DB_BOMBER_MOVE, DB_BOMBER_COST, true),
                                    };
                                    dbLoc.weapon = [](int att, int def, int dist) -> double {
                                        if (dist != 1) return 0.0;
                                        if (att == 2 && (def == 0 || def == 1)) return 105.0;
                                        if (att == 1 && def == 2) return 75.0;
                                        return 0.0;
                                    };
                                    const BattlefieldKnowledge dbKnowledge = BattlefieldKnowledge::forTest(DB_W, DB_H, {
                                        makeKnown(POS_EAST_PLAIN, 0, DB_INF_MOVE, 1, 1, true, true, false),
                                        makeKnown(POS_FLAK_HQ, 0, DB_FLAK_MOVE, 1, 1, true, true, false),
                                        makeKnown(POS_DISTANT_BOMBER, 1, DB_BOMBER_MOVE, 1, 1, true, true, false),
                                    });
                                    auto mkDbMove = [](int uid, TilePoint orig, TilePoint dst, MilliFunds cost) {
                                        CandidateBundle b;
                                        b.bundle.unitId = uid;
                                        b.bundle.origin = orig;
                                        b.bundle.destination = dst;
                                        b.bundle.path = orig == dst ? std::vector<TilePoint>{orig} : std::vector<TilePoint>{orig, dst};
                                        b.valuation.valid = true;
                                        b.actor.hpSteps = UNIT_HP_STEPS;
                                        b.actor.replacementCost = cost;
                                        auto tf = std::make_shared<ReplyTileFacts>();
                                        tf->target = dst;
                                        auto rf = std::make_shared<ReplyFacts>();
                                        rf->tile = tf;
                                        rf->actorRealHp = static_cast<double>(UNIT_HP_STEPS);
                                        b.replyFacts = rf;
                                        return b;
                                    };
                                    AssignmentInput dbIn;
                                    dbIn.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                                    dbIn.unitLinks = {
                                        {ID_DB_INF, POS_EAST_PLAIN}, {ID_DB_FLAK, POS_FLAK_HQ}, {ID_DB_BOMBER, POS_DISTANT_BOMBER},
                                    };
                                    const CandidateBundle infCorner = mkDbMove(0, POS_EAST_PLAIN, POS_CORNER_MTN, DB_INF_COST);
                                    const CandidateBundle infEast = mkDbMove(0, POS_EAST_PLAIN, POS_EAST_PLAIN, DB_INF_COST);
                                    const CandidateBundle flakHq = mkDbMove(1, POS_FLAK_HQ, POS_FLAK_HQ, DB_FLAK_COST);
                                    const CandidateBundle flakFwd = mkDbMove(1, POS_FLAK_HQ, POS_FLAK_FWD, DB_FLAK_COST);
                                    dbIn.actors = {
                                        {0, ID_DB_INF, {infCorner, infEast}},
                                        {1, ID_DB_FLAK, {flakHq, flakFwd}},
                                    };
                                    TurnPlan dbPlan;
                                    const auto a0 = dbPlan.addAction(plannedActionFrom(dbIn.actionIds, dbIn.unitLinks, ID_DB_INF, infCorner));
                                    dbPlan.claimDestination(a0, POS_CORNER_MTN);
                                    const auto a1 = dbPlan.addAction(plannedActionFrom(dbIn.actionIds, dbIn.unitLinks, ID_DB_FLAK, flakHq));
                                    dbPlan.claimDestination(a1, POS_FLAK_HQ);
                                    const auto dbOrd = dbPlan.executionOrder().order;
                                    const std::vector<MasterActorSelection> dbSel{
                                        {ID_DB_INF, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                                        {ID_DB_FLAK, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                                    };
                                    const auto dbBuilt = buildMasterAssignmentProblem(dbIn, {
                                        .sessionIdentity = DB_SESS, .selections = dbSel, .pIncumbentPlan = &dbPlan, .incumbentExecutionOrder = dbOrd});
                                    PropertyStockField dbField = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                                        .width = DB_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON, .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS,
                                        .movementPoints = CAP_MOVE_PTS, .rowX = 0, .carried = 0,
                                        .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                                    });
                                    const ReplyBoard dbBoard{.width = DB_W, .height = DB_H, .combat = dbPtr};
                                    std::int64_t dbWork = UNIFIED_SEARCH_WORK_BUDGET;
                                    dbLoc.workLeft = &dbWork;
                                    UnifiedTeamEvaluator dbEval(
                                        *dbBuilt.problem, dbKnowledge, dbField, {}, dbLoc, dbBoard, 1, dbWork,
                                        [](const ReplyPassEvaluation &) {
                                            return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                                                {TerminalClass::Unresolved, 0, 0, 0}};
                                        },
                                        [](const ReplyPassEvaluation &) { return 0; });
                                    const UnifiedTeamScore scCornerHq = dbEval.evaluate(std::array<int, 2>{0, 0});
                                    const UnifiedTeamScore scEastFwd = dbEval.evaluate(std::array<int, 2>{1, 1});
                                    expect(scCornerHq.valid && scEastFwd.valid && scEastFwd.strictlyBetterThan(scCornerHq),
                                           "v4.20 distant Bomber D_enemy test: advancing FLAK+INF east beats fleeing to corner 4-star mountain and parking FLAK at HQ");
                                }

                                // v4.20 friendly 3-unit wallbreak + 4th-unit breakthrough test (3 attackers across 3 clear adjacent spaces kill 10 HP blocker).
                                {
                                    constexpr int FWB_W = 10;
                                    constexpr int FWB_H = 8;
                                    constexpr int FWB_MOVE = 6;
                                    constexpr int FWB_ARTY_MAX_R = 3;
                                    constexpr int FWB_SESS = 997;
                                    constexpr int ID_FWB_K1 = 9970;
                                    constexpr int ID_FWB_K2 = 9971;
                                    constexpr int ID_FWB_K3 = 9972;
                                    constexpr int ID_FWB_MOVER = 9973;
                                    constexpr int ID_FWB_BLOCKER = 9974;
                                    constexpr int ID_FWB_ARTY = 9975;
                                    constexpr MilliFunds FWB_KILLER_COST = 7'000'000;
                                    constexpr MilliFunds FWB_MOVER_COST = 7'000'000;
                                    constexpr MilliFunds FWB_BLOCKER_COST = 7'000'000;
                                    constexpr MilliFunds FWB_ARTY_COST = 15'000'000;
                                    constexpr std::int32_t FWB_KILLER_STEPS = 4;
                                    constexpr double FWB_KILLER_DMG = 40.0;
                                    constexpr double FWB_MOVER_DMG = 105.0;
                                    constexpr TilePoint POS_FK1{2, 3};
                                    constexpr TilePoint POS_FK2{4, 1};
                                    constexpr TilePoint POS_FK3{4, 5};
                                    constexpr TilePoint POS_FMOVER{1, 3};
                                    constexpr TilePoint POS_EBLOCK{4, 3};
                                    constexpr TilePoint POS_EARTY{5, 3};
                                    constexpr TilePoint ADJ_WEST{3, 3};
                                    constexpr TilePoint ADJ_NORTH{4, 2};
                                    constexpr TilePoint ADJ_SOUTH{4, 4};

                                    MobilityCostGrid fwbGrid(FWB_W, FWB_H);
                                    for (int y = 0; y < FWB_H; ++y)
                                        for (int x = 0; x < FWB_W; ++x)
                                            fwbGrid.setTileCost(x, y, 1);
                                    // Impassable wall along x=5 except (5,3) so POS_EBLOCK at (4,3) genuinely blocks access to POS_EARTY.
                                    for (int y = 0; y < FWB_H; ++y)
                                    {
                                        if (y != POS_EARTY.y)
                                            fwbGrid.setTileCost(POS_EARTY.x, y, IMPASSABLE_COST);
                                    }
                                    fwbGrid.setTileCost(POS_EARTY.x + 1, POS_EARTY.y, IMPASSABLE_COST);
                                    auto fwbPtr = std::make_shared<CombatTerrain>();
                                    CombatTerrain & fwbLoc = *fwbPtr;
                                    fwbLoc.width = FWB_W;
                                    fwbLoc.height = FWB_H;
                                    fwbLoc.grids.push_back(fwbGrid);
                                    auto mkFwbPawn = [](int uid, TilePoint t, int mv, MilliFunds cost, bool enemy) {
                                        CombatPawn p;
                                        p.present = true;
                                        p.enemy = enemy;
                                        p.grid = 0;
                                        p.travelGrid = 0;
                                        p.movement = mv;
                                        p.tile = t;
                                        p.engineUnitId = uid;
                                        p.replacementCost = cost;
                                        p.realHp = static_cast<double>(UNIT_HP_STEPS);
                                        return p;
                                    };
                                    fwbLoc.units = {
                                        mkFwbPawn(ID_FWB_K1, POS_FK1, FWB_MOVE, FWB_KILLER_COST, false),
                                        mkFwbPawn(ID_FWB_K2, POS_FK2, FWB_MOVE, FWB_KILLER_COST, false),
                                        mkFwbPawn(ID_FWB_K3, POS_FK3, FWB_MOVE, FWB_KILLER_COST, false),
                                        mkFwbPawn(ID_FWB_MOVER, POS_FMOVER, FWB_MOVE, FWB_MOVER_COST, false),
                                        mkFwbPawn(ID_FWB_BLOCKER, POS_EBLOCK, FWB_MOVE, FWB_BLOCKER_COST, true),
                                        mkFwbPawn(ID_FWB_ARTY, POS_EARTY, 0, FWB_ARTY_COST, true),
                                    };
                                    fwbLoc.weapon = [](int att, int def, int dist) -> double {
                                        if (att == 5 && def <= 3 && dist >= 2 && dist <= FWB_ARTY_MAX_R)
                                            return FWB_KILLER_DMG;
                                        if (dist != 1) return 0.0;
                                        if ((att == 0 || att == 1 || att == 2) && def == 4) return FWB_KILLER_DMG;
                                        if (att == 3 && def == 5) return FWB_MOVER_DMG;
                                        if (att == 4 && def <= 3) return 5.0;
                                        return 0.0;
                                    };
                                    fwbLoc.ownFire = [](int att, TilePoint, int def, double, double defHp, std::array<int, 2>) -> OwnFireReport {
                                        if ((att == 0 || att == 1 || att == 2) && def == 4)
                                            return OwnFireReport{
                                                .damage = FWB_KILLER_DMG,
                                                .counter = defHp > (FWB_KILLER_DMG / 10.0) ? 5.0 : 0.0,
                                                .weapon = 0,
                                                .counterWeapon = defHp > (FWB_KILLER_DMG / 10.0) ? 0 : -1};
                                        if (att == 3 && def == 5)
                                            return OwnFireReport{.damage = FWB_MOVER_DMG, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                                        return OwnFireReport{};
                                    };
                                    const BattlefieldKnowledge fwbKnowledge = BattlefieldKnowledge::forTest(FWB_W, FWB_H, {
                                        makeKnown(POS_FK1, 0, FWB_MOVE, 1, 1, true, true, false),
                                        makeKnown(POS_FK2, 0, FWB_MOVE, 1, 1, true, true, false),
                                        makeKnown(POS_FK3, 0, FWB_MOVE, 1, 1, true, true, false),
                                        makeKnown(POS_FMOVER, 0, FWB_MOVE, 1, 1, true, true, false),
                                        makeKnown(POS_EBLOCK, 1, FWB_MOVE, 1, 1, true, true, false),
                                        makeKnown(POS_EARTY, 1, 0, 2, FWB_ARTY_MAX_R, true, false, false),
                                    });
                                    auto mkFwbWait = [](int uid, TilePoint orig, MilliFunds cost) {
                                        CandidateBundle b;
                                        b.bundle.unitId = uid;
                                        b.bundle.origin = orig;
                                        b.bundle.destination = orig;
                                        b.bundle.path = {orig};
                                        b.valuation.valid = true;
                                        b.actor.hpSteps = UNIT_HP_STEPS;
                                        b.actor.replacementCost = cost;
                                        auto tf = std::make_shared<ReplyTileFacts>();
                                        tf->target = orig;
                                        auto rf = std::make_shared<ReplyFacts>();
                                        rf->tile = tf;
                                        rf->actorRealHp = static_cast<double>(UNIT_HP_STEPS);
                                        b.replyFacts = rf;
                                        return b;
                                    };
                                    auto mkFwbFire = [&](int uid, TilePoint orig, TilePoint dst, MilliFunds cost,
                                                         int tgtKi, MilliFunds tgtCost, std::int32_t dmgSteps,
                                                         double dmgPct, double cntPct,
                                                         std::vector<std::int32_t> reqKills,
                                                         std::vector<std::int32_t> reqKis = {}) {
                                        CandidateBundle b = mkFwbWait(uid, orig, cost);
                                        b.bundle.destination = dst;
                                        b.bundle.path = {orig, dst};
                                        auto tf = std::make_shared<ReplyTileFacts>();
                                        tf->target = dst;
                                        auto rf = std::make_shared<ReplyFacts>();
                                        rf->tile = tf;
                                        rf->actorRealHp = static_cast<double>(UNIT_HP_STEPS);
                                        b.replyFacts = rf;
                                        FireFacts ff;
                                        ff.targetUnitId = tgtKi;
                                        ff.targetReplacementCost = tgtCost;
                                        ff.targetHpSteps = UNIT_HP_STEPS;
                                        ff.targetRealHp = static_cast<double>(UNIT_HP_STEPS);
                                        ff.damageSteps = dmgSteps;
                                        ff.counterSteps = static_cast<std::int32_t>(cntPct / 10.0);
                                        ff.isolated = OwnFireReport{.damage = dmgPct, .counter = cntPct, .weapon = 0, .counterWeapon = cntPct > 0.0 ? 0 : -1};
                                        b.bundle.components.push_back(fireComponent(ff));
                                        b.requiredKilledEnemyIds = std::move(reqKills);
                                        b.requiredKilledKnowledgeIndices = std::move(reqKis);
                                        return b;
                                    };
                                    // All 3 killers share ADJ_WEST first, plus their distinct clear adjacent tiles (ADJ_NORTH / ADJ_SOUTH).
                                    std::vector<CandidateBundle> cK1{
                                        mkFwbWait(0, POS_FK1, FWB_KILLER_COST),
                                        mkFwbFire(0, POS_FK1, ADJ_WEST, FWB_KILLER_COST, 4, FWB_BLOCKER_COST, FWB_KILLER_STEPS, FWB_KILLER_DMG, 5.0, {}),
                                        mkFwbFire(0, POS_FK1, ADJ_NORTH, FWB_KILLER_COST, 4, FWB_BLOCKER_COST, FWB_KILLER_STEPS, FWB_KILLER_DMG, 5.0, {}),
                                    };
                                    std::vector<CandidateBundle> cK2{
                                        mkFwbWait(1, POS_FK2, FWB_KILLER_COST),
                                        mkFwbFire(1, POS_FK2, ADJ_WEST, FWB_KILLER_COST, 4, FWB_BLOCKER_COST, FWB_KILLER_STEPS, FWB_KILLER_DMG, 5.0, {}),
                                        mkFwbFire(1, POS_FK2, ADJ_NORTH, FWB_KILLER_COST, 4, FWB_BLOCKER_COST, FWB_KILLER_STEPS, FWB_KILLER_DMG, 5.0, {}),
                                    };
                                    std::vector<CandidateBundle> cK3{
                                        mkFwbWait(2, POS_FK3, FWB_KILLER_COST),
                                        mkFwbFire(2, POS_FK3, ADJ_WEST, FWB_KILLER_COST, 4, FWB_BLOCKER_COST, FWB_KILLER_STEPS, FWB_KILLER_DMG, 5.0, {}),
                                        mkFwbFire(2, POS_FK3, ADJ_SOUTH, FWB_KILLER_COST, 4, FWB_BLOCKER_COST, FWB_KILLER_STEPS, FWB_KILLER_DMG, 5.0, {}),
                                    };
                                    std::vector<CandidateBundle> cMover{
                                        mkFwbWait(3, POS_FMOVER, FWB_MOVER_COST),
                                        mkFwbFire(3, POS_FMOVER, POS_EBLOCK, FWB_MOVER_COST, 5, FWB_ARTY_COST, UNIT_HP_STEPS, FWB_MOVER_DMG, 0.0, {ID_FWB_BLOCKER}, {4}),
                                    };
                                    AssignmentInput fwbIn;
                                    fwbIn.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                                    fwbIn.unitLinks = {
                                        {ID_FWB_K1, POS_FK1}, {ID_FWB_K2, POS_FK2}, {ID_FWB_K3, POS_FK3},
                                        {ID_FWB_MOVER, POS_FMOVER}, {ID_FWB_BLOCKER, POS_EBLOCK}, {ID_FWB_ARTY, POS_EARTY},
                                    };
                                    fwbIn.actors = {
                                        {0, ID_FWB_K1, cK1}, {1, ID_FWB_K2, cK2}, {2, ID_FWB_K3, cK3}, {3, ID_FWB_MOVER, cMover},
                                    };
                                    TurnPlan fwbPlan;
                                    const auto fa0 = fwbPlan.addAction(plannedActionFrom(fwbIn.actionIds, fwbIn.unitLinks, ID_FWB_K1, cK1[0]));
                                    fwbPlan.claimDestination(fa0, POS_FK1);
                                    const auto fa1 = fwbPlan.addAction(plannedActionFrom(fwbIn.actionIds, fwbIn.unitLinks, ID_FWB_K2, cK2[0]));
                                    fwbPlan.claimDestination(fa1, POS_FK2);
                                    const auto fa2 = fwbPlan.addAction(plannedActionFrom(fwbIn.actionIds, fwbIn.unitLinks, ID_FWB_K3, cK3[0]));
                                    fwbPlan.claimDestination(fa2, POS_FK3);
                                    const auto fa3 = fwbPlan.addAction(plannedActionFrom(fwbIn.actionIds, fwbIn.unitLinks, ID_FWB_MOVER, cMover[0]));
                                    fwbPlan.claimDestination(fa3, POS_FMOVER);
                                    const auto fwbOrd = fwbPlan.executionOrder().order;
                                    const std::vector<MasterActorSelection> fwbSel{
                                        {ID_FWB_K1, fa0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                                        {ID_FWB_K2, fa1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                                        {ID_FWB_K3, fa2, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                                        {ID_FWB_MOVER, fa3, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                                    };
                                    const auto fwbBuilt = buildMasterAssignmentProblem(fwbIn, {
                                        .sessionIdentity = FWB_SESS, .selections = fwbSel, .pIncumbentPlan = &fwbPlan, .incumbentExecutionOrder = fwbOrd});
                                    PropertyStockField fwbField = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                                        .width = FWB_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON, .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS,
                                        .movementPoints = CAP_MOVE_PTS, .rowX = 0, .carried = 0,
                                        .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                                    });
                                    const ReplyBoard fwbBoard{.width = FWB_W, .height = FWB_H, .combat = fwbPtr};
                                    std::int64_t fwbWork = UNIFIED_SEARCH_WORK_BUDGET;
                                    fwbLoc.workLeft = &fwbWork;
                                    const std::vector<int> fwbStart{0, 0, 0, 0};
                                    const std::vector<int> fwbEmpty;
                                    const auto fwbRes = optimizeUnifiedTeam(
                                        *fwbBuilt.problem, fwbKnowledge, fwbField, {}, fwbLoc, fwbBoard,
                                        fwbStart, fwbEmpty, 1, fwbWork,
                                        [](const ReplyPassEvaluation &) {
                                            return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                                                {TerminalClass::Unresolved, 0, 0, 0}};
                                        },
                                        [](const ReplyPassEvaluation &) { return 0; },
                                        [](std::span<const int>) { return true; });
                                    expect(fwbRes.bestTeam.size() == 4 && fwbRes.bestTeam[3] == 1 &&
                                               fwbRes.bestTeam[0] != 0 && fwbRes.bestTeam[1] != 0 && fwbRes.bestTeam[2] != 0,
                                           "v4.20 friendly 3-unit wallbreak test: 3 killers occupy 3 distinct clear spaces to kill blocker and unlock 4th unit breakthrough kill on Artillery");
                                }
    }
}
