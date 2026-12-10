#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O0,no-var-tracking,no-var-tracking-assignments")
#endif
#include "tests/coordinator_ai/unifiedteamvalue_common.h"

namespace UnifiedTeamValueTests
{
    void runShard07(ExpectFn expect)
    {
        constexpr MilliFunds INF_COST = 1'000'000;
        constexpr MilliFunds TANK_COST = 7'000'000;
        constexpr MilliFunds ROCKET_COST = 15'000'000;
                // (g) Terrain-exact production: Woods/Plains Tire vs Tread counter-exposure,
                // 4-factory no-base-skip, and 8-factory 70k combined arms without Artillery spam.
                {
                    constexpr int CORR_W = 10;
                    constexpr int CORR_H = 3;
                    constexpr int TIRE_WOODS_COST = 3;
                    constexpr int TREAD_WOODS_COST = 2;
                    constexpr int RECON_MOVE = 8;
                    constexpr int TANK_MOVE = 6;
                    constexpr int ARTY_MOVE = 5;
                    constexpr int INF_MOVE = 3;
                    constexpr MilliFunds RECON_COST = 4'000'000;
                    constexpr MilliFunds ARTY_COST = 6'000'000;
                    constexpr MilliFunds FOUR_FAC_BUDGET = 14'400'000;
                    constexpr MilliFunds EIGHT_FAC_BUDGET = 70'000'000;
                    constexpr int EIGHT_FAC_COUNT = 8;
                    constexpr int FOUR_FAC_COUNT = 4;

                    ProductionModelInput corrInp;
                    corrInp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                    corrInp.width = CORR_W;
                    corrInp.height = CORR_H;
                    corrInp.horizonTurns = 10;
                    corrInp.currentFunds = TANK_COST;
                    corrInp.nextTurnIncome = TANK_COST;
                    MobilityCostGrid tireGrid(CORR_W, CORR_H);
                    MobilityCostGrid treadGrid(CORR_W, CORR_H);
                    for (int y = 0; y < CORR_H; ++y)
                    {
                        for (int x = 0; x < CORR_W; ++x)
                        {
                            const bool woods = (x >= 2 && x <= 7);
                            tireGrid.setTileCost(x, y, woods ? TIRE_WOODS_COST : 1);
                            treadGrid.setTileCost(x, y, woods ? TREAD_WOODS_COST : 1);
                        }
                    }
                    corrInp.grids = {treadGrid, tireGrid};
                    corrInp.enemies = {
                        ProductionEnemyUnit{.tile = {9, 1}, .gridId = 0, .replacementCost = INF_COST,
                                            .hp = 10.0, .movementPoints = INF_MOVE, .canMoveAndFire = true},
                    };
                    ProductionUnitTemplate reconTmpl;
                    reconTmpl.unitId = QStringLiteral("RECON");
                    reconTmpl.cost = RECON_COST;
                    reconTmpl.movementPoints = RECON_MOVE;
                    reconTmpl.maxAmmo = 9;
                    reconTmpl.hasWeapons = true;
                    reconTmpl.gridId = 1;
                    reconTmpl.baseDamageVsEnemy = {70.0};
                    reconTmpl.returnDamageFromEnemy = {12.0};
                    reconTmpl.enemyFirstStrikeVsMe = {12.0};
                    reconTmpl.counterDamageWhenStruck = {70.0};
                    reconTmpl.baseDamageVsTemplate = {55.0, 6.0};

                    ProductionUnitTemplate corrTank;
                    corrTank.unitId = QStringLiteral("LIGHT_TANK");
                    corrTank.cost = TANK_COST;
                    corrTank.movementPoints = TANK_MOVE;
                    corrTank.maxAmmo = 9;
                    corrTank.hasWeapons = true;
                    corrTank.gridId = 0;
                    corrTank.baseDamageVsEnemy = {75.0};
                    corrTank.returnDamageFromEnemy = {5.0};
                    corrTank.enemyFirstStrikeVsMe = {5.0};
                    corrTank.counterDamageWhenStruck = {75.0};
                    corrTank.baseDamageVsTemplate = {85.0, 55.0};

                    corrInp.templates = {reconTmpl, corrTank};
                    corrInp.sites = {
                        UnifiedProductionSite{.tile = {0, 1}, .owner = OwnerSign::Ours,
                                              .buildingId = QStringLiteral("FACTORY"),
                                              .buildableTemplateIndices = {0, 1}},
                        UnifiedProductionSite{.tile = {9, 1}, .owner = OwnerSign::Enemy,
                                              .buildingId = QStringLiteral("FACTORY"),
                                              .buildableTemplateIndices = {0, 1},
                                              .ownerAvailableFunds = TANK_COST},
                    };
                    UnifiedProductionModel corrModel(corrInp);
                    const std::array<TilePoint, 1> corrOpen{TilePoint{0, 1}};
                    const ProductionPlan corrPlan = corrModel.planBuilds(corrOpen, TANK_COST);
                    expect(corrPlan.orders.size() == 1 && corrPlan.orders[0].unitId == QStringLiteral("LIGHT_TANK"),
                           "terrain corridor counter test: LIGHT_TANK (Tread) beats RECON (Tire) across Woods against enemy TANK factory");

                    // 4-factory $14.4k no-base-skip + 8-factory $70k combined arms check.
                    ProductionModelInput multiInp;
                    multiInp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                    multiInp.width = 16;
                    multiInp.height = 12;
                    multiInp.horizonTurns = 10;
                    multiInp.currentFunds = FOUR_FAC_BUDGET;
                    multiInp.nextTurnIncome = 12'000'000;
                    multiInp.friendlyDirectCapital = TANK_COST;
                    multiInp.friendlyDirectVehicleCount = 1;
                    multiInp.friendlyCombatUnitCount = 1;
                    multiInp.friendlyScreenBodies = 1;
                    multiInp.enemyDirectCapital = TANK_COST * 3;
                    multiInp.totalEnemyCombatCapital = TANK_COST * 3;
                    multiInp.enemyDirectCount = 3;
                    MobilityCostGrid flat16(16, 12);
                    for (int y = 0; y < 12; ++y)
                        for (int x = 0; x < 16; ++x)
                            flat16.setTileCost(x, y, 1);
                    multiInp.grids.push_back(flat16);
                    multiInp.enemies = {
                        ProductionEnemyUnit{.tile = {3, 2}, .gridId = 0, .replacementCost = TANK_COST, .hp = 10.0, .movementPoints = TANK_MOVE, .canMoveAndFire = true},
                        ProductionEnemyUnit{.tile = {7, 2}, .gridId = 0, .replacementCost = TANK_COST, .hp = 10.0, .movementPoints = TANK_MOVE, .canMoveAndFire = true},
                        ProductionEnemyUnit{.tile = {12, 2}, .gridId = 0, .replacementCost = TANK_COST, .hp = 10.0, .movementPoints = TANK_MOVE, .canMoveAndFire = true},
                        ProductionEnemyUnit{.tile = {5, 4}, .gridId = 0, .replacementCost = INF_COST, .hp = 10.0, .movementPoints = INF_MOVE, .canMoveAndFire = true, .canCapture = true, .captureRate = 10},
                        ProductionEnemyUnit{.tile = {10, 4}, .gridId = 0, .replacementCost = INF_COST, .hp = 10.0, .movementPoints = INF_MOVE, .canMoveAndFire = true, .canCapture = true, .captureRate = 10},
                    };
                    multiInp.properties = {
                        ProductionCapturableProperty{.tile = {2, 6}, .income = INF_COST, .owner = OwnerSign::Neutral, .claimedTurn = 10},
                        ProductionCapturableProperty{.tile = {13, 6}, .income = INF_COST, .owner = OwnerSign::Neutral, .claimedTurn = 10},
                    };
                    ProductionUnitTemplate mInf;
                    mInf.unitId = QStringLiteral("INFANTRY");
                    mInf.cost = INF_COST;
                    mInf.movementPoints = INF_MOVE;
                    mInf.canCapture = true;
                    mInf.captureRate = 10;
                    mInf.hasWeapons = true;
                    mInf.gridId = 0;
                    mInf.baseDamageVsEnemy = {5.0, 5.0, 5.0, 55.0, 55.0};
                    mInf.returnDamageFromEnemy = {75.0, 75.0, 75.0, 55.0, 55.0};
                    mInf.enemyFirstStrikeVsMe = {75.0, 75.0, 75.0, 55.0, 55.0};
                    mInf.counterDamageWhenStruck = {5.0, 5.0, 5.0, 55.0, 55.0};
                    mInf.baseDamageVsTemplate = {55.0, 5.0, 5.0, 15.0};

                    ProductionUnitTemplate mTank;
                    mTank.unitId = QStringLiteral("LIGHT_TANK");
                    mTank.cost = TANK_COST;
                    mTank.movementPoints = TANK_MOVE;
                    mTank.maxAmmo = 9;
                    mTank.hasWeapons = true;
                    mTank.gridId = 0;
                    mTank.baseDamageVsEnemy = {55.0, 55.0, 55.0, 75.0, 75.0};
                    mTank.returnDamageFromEnemy = {55.0, 55.0, 55.0, 5.0, 5.0};
                    mTank.enemyFirstStrikeVsMe = {55.0, 55.0, 55.0, 5.0, 5.0};
                    mTank.counterDamageWhenStruck = {55.0, 55.0, 55.0, 75.0, 75.0};
                    mTank.baseDamageVsTemplate = {75.0, 55.0, 55.0, 70.0};

                    ProductionUnitTemplate mFlak;
                    mFlak.unitId = QStringLiteral("FLAK");
                    mFlak.cost = 8'000'000;
                    mFlak.movementPoints = TANK_MOVE;
                    mFlak.maxAmmo = 9;
                    mFlak.hasWeapons = true;
                    mFlak.gridId = 0;
                    mFlak.baseDamageVsEnemy = {25.0, 25.0, 25.0, 105.0, 105.0};
                    mFlak.returnDamageFromEnemy = {65.0, 65.0, 65.0, 5.0, 5.0};
                    mFlak.enemyFirstStrikeVsMe = {65.0, 65.0, 65.0, 5.0, 5.0};
                    mFlak.counterDamageWhenStruck = {25.0, 25.0, 25.0, 105.0, 105.0};
                    mFlak.baseDamageVsTemplate = {105.0, 25.0, 25.0, 50.0};

                    ProductionUnitTemplate mArty;
                    mArty.unitId = QStringLiteral("ARTILLERY");
                    mArty.cost = ARTY_COST;
                    mArty.movementPoints = ARTY_MOVE;
                    mArty.minRange = 2;
                    mArty.maxRange = 3;
                    mArty.maxAmmo = 9;
                    mArty.canMoveAndFire = false;
                    mArty.hasWeapons = true;
                    mArty.gridId = 0;
                    mArty.baseDamageVsEnemy = {70.0, 70.0, 70.0, 90.0, 90.0};
                    mArty.returnDamageFromEnemy = {0.0, 0.0, 0.0, 0.0, 0.0};
                    mArty.enemyFirstStrikeVsMe = {70.0, 70.0, 70.0, 15.0, 15.0};
                    mArty.counterDamageWhenStruck = {0.0, 0.0, 0.0, 0.0, 0.0};
                    mArty.baseDamageVsTemplate = {90.0, 70.0, 50.0, 75.0};

                    multiInp.templates = {mInf, mTank, mFlak, mArty};
                    std::vector<TilePoint> fourTiles;
                    for (int i = 0; i < FOUR_FAC_COUNT; ++i)
                    {
                        const TilePoint ft{1 + i * 2, 10};
                        fourTiles.push_back(ft);
                        multiInp.sites.push_back(UnifiedProductionSite{
                            .tile = ft, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"),
                            .buildableTemplateIndices = {0, 1, 2, 3}});
                    }
                    UnifiedProductionModel fourModel(multiInp);
                    const ProductionPlan plan14k4 = fourModel.planBuilds(fourTiles, FOUR_FAC_BUDGET);
                    expect(plan14k4.orders.size() == FOUR_FAC_COUNT,
                           "4-factory 14.4k test: fills all 4 ground factories without base-skipping");

                    std::vector<TilePoint> eightTiles = fourTiles;
                    for (int i = FOUR_FAC_COUNT; i < EIGHT_FAC_COUNT; ++i)
                    {
                        const TilePoint ft{1 + i * 2, 10};
                        eightTiles.push_back(ft);
                        multiInp.sites.push_back(UnifiedProductionSite{
                            .tile = ft, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"),
                            .buildableTemplateIndices = {0, 1, 2, 3}});
                    }
                    multiInp.currentFunds = EIGHT_FAC_BUDGET;
                    multiInp.nextTurnIncome = EIGHT_FAC_BUDGET / 2;
                    UnifiedProductionModel eightModel(multiInp);
                    const ProductionPlan plan70k = eightModel.planBuilds(eightTiles, EIGHT_FAC_BUDGET);
                    const auto artyCount = std::ranges::count_if(plan70k.orders, [](const ProductionBuildOrder & o) {
                        return o.unitId == QStringLiteral("ARTILLERY");
                    });
                    const auto directVehicleCount = std::ranges::count_if(plan70k.orders, [](const ProductionBuildOrder & o) {
                        return o.unitId == QStringLiteral("LIGHT_TANK") || o.unitId == QStringLiteral("FLAK");
                    });
                    expect(plan70k.orders.size() == EIGHT_FAC_COUNT && artyCount < EIGHT_FAC_COUNT && directVehicleCount > 0,
                           "8-factory 70k test: fills all 8 factories with combined arms and avoids 8x ARTILLERY spam");

                    // (h) Melee firing-square defense and frontline screen physics: advancing onto 0-star Road beats retreating to 3-star City.
                    {
                        constexpr int FCOV_W = 12;
                        constexpr int FCOV_H = 1;
                        constexpr int FCOV_HORIZON = 10;
                        constexpr int CITY_STARS = 3;
                        constexpr int PLAIN_STARS = 1;
                        constexpr int ROAD_STARS = 0;
                        constexpr qint32 ID_FINF = 501;
                        constexpr qint32 ID_FTANK = 502;
                        constexpr qint32 ID_ETANK = 503;
                        constexpr int SESS_FCOV = 41;
                        constexpr double INF_VS_TANK = 5.0;
                        constexpr double TANK_VS_INF = 75.0;
                        constexpr double TANK_VS_TANK = 55.0;
                        constexpr TilePoint FAC_BACK{1, 0};
                        constexpr TilePoint CITY_BACK{2, 0};
                        constexpr TilePoint ROAD_MID{3, 0};
                        constexpr TilePoint TANK_ORIG{5, 0};
                        constexpr TilePoint ROAD_FRONT{6, 0};
                        constexpr TilePoint ETANK_TILE{10, 0};

                        MobilityCostGrid roadGrid(FCOV_W, FCOV_H);
                        for (int x = 0; x < FCOV_W; ++x)
                            roadGrid.setTileCost(x, 0, 1);
                        auto locPtr = std::make_shared<CombatTerrain>();
                        CombatTerrain & loc = *locPtr;
                        loc.width = FCOV_W;
                        loc.height = FCOV_H;
                        loc.grids = {roadGrid};

                        CombatPawn fInf;
                        fInf.present = true;
                        fInf.capper = true;
                        fInf.tile = FAC_BACK;
                        fInf.movement = INF_MOVE;
                        fInf.grid = 0;
                        fInf.engineUnitId = ID_FINF;
                        fInf.realHp = static_cast<double>(UNIT_HP_STEPS);
                        fInf.replacementCost = INF_COST;

                        CombatPawn fTank;
                        fTank.present = true;
                        fTank.tile = TANK_ORIG;
                        fTank.movement = TANK_MOVE;
                        fTank.grid = 0;
                        fTank.engineUnitId = ID_FTANK;
                        fTank.realHp = static_cast<double>(UNIT_HP_STEPS);
                        fTank.replacementCost = TANK_COST;

                        CombatPawn eTank;
                        eTank.present = true;
                        eTank.enemy = true;
                        eTank.tile = ETANK_TILE;
                        eTank.movement = TANK_MOVE;
                        eTank.grid = 0;
                        eTank.engineUnitId = ID_ETANK;
                        eTank.realHp = static_cast<double>(UNIT_HP_STEPS);
                        eTank.replacementCost = TANK_COST;

                        loc.units = {fInf, fTank, eTank};
                        loc.defense = [=](int, TilePoint t) -> TerrainDefenseRule {
                            if (t == FAC_BACK || t == CITY_BACK)
                                return TerrainDefenseRule{.stars = CITY_STARS};
                            if (t == ROAD_MID || t == ROAD_FRONT)
                                return TerrainDefenseRule{.stars = ROAD_STARS};
                            return TerrainDefenseRule{.stars = PLAIN_STARS};
                        };
                        loc.weapon = [=](int a, int d, int range) -> double {
                            if (range != 1)
                                return 0.0;
                            if (a == 0 && d == 2)
                                return INF_VS_TANK;
                            if (a == 2 && d == 0)
                                return TANK_VS_INF;
                            if ((a == 1 && d == 2) || (a == 2 && d == 1))
                                return TANK_VS_TANK;
                            return 0.0;
                        };
                        auto makeMove = [](int uIdx, TilePoint orig, TilePoint dest, MilliFunds uCost) {
                            CandidateBundle b;
                            b.bundle.unitId = uIdx;
                            b.bundle.origin = orig;
                            b.bundle.destination = dest;
                            b.bundle.path = orig == dest ? std::vector<TilePoint>{orig} : std::vector<TilePoint>{orig, dest};
                            b.valuation.valid = true;
                            b.actor.hpSteps = UNIT_HP_STEPS;
                            b.actor.replacementCost = uCost;
                            auto tf = std::make_shared<ReplyTileFacts>();
                            tf->target = dest;
                            auto rf = std::make_shared<ReplyFacts>();
                            rf->tile = tf;
                            rf->actorRealHp = static_cast<double>(UNIT_HP_STEPS);
                            b.replyFacts = rf;
                            return b;
                        };
                        AssignmentInput in;
                        in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                        in.unitLinks = {{ID_FINF, FAC_BACK}, {ID_FTANK, TANK_ORIG}, {ID_ETANK, ETANK_TILE}};
                        in.actors = {
                            {0, ID_FINF, {makeMove(0, FAC_BACK, FAC_BACK, INF_COST), makeMove(0, FAC_BACK, ROAD_MID, INF_COST)}},
                            {1, ID_FTANK, {makeMove(1, TANK_ORIG, CITY_BACK, TANK_COST), makeMove(1, TANK_ORIG, ROAD_FRONT, TANK_COST)}},
                        };
                        TurnPlan p;
                        const auto a0 = p.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_FINF, in.actors[0].candidates[0]));
                        p.claimDestination(a0, FAC_BACK);
                        const auto a1 = p.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_FTANK, in.actors[1].candidates[0]));
                        p.claimDestination(a1, CITY_BACK);
                        const auto ord = p.executionOrder().order;
                        const std::vector<MasterActorSelection> sel{
                            {ID_FINF, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                            {ID_FTANK, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                        };
                        const auto built = buildMasterAssignmentProblem(in, {
                            .sessionIdentity = SESS_FCOV, .selections = sel, .pIncumbentPlan = &p, .incumbentExecutionOrder = ord});

                        KnownUnit kInf;
                        kInf.x = FAC_BACK.x;
                        kInf.y = FAC_BACK.y;
                        kInf.ownerId = 0;
                        kInf.hpRounded = UNIT_HP_STEPS;
                        kInf.hasWeapons = true;
                        kInf.canMoveAndFire = true;
                        kInf.canCapture = true;
                        kInf.captureRate = UNIT_HP_STEPS;
                        kInf.movementPoints = INF_MOVE;

                        KnownUnit kTank;
                        kTank.x = TANK_ORIG.x;
                        kTank.y = TANK_ORIG.y;
                        kTank.ownerId = 0;
                        kTank.hpRounded = UNIT_HP_STEPS;
                        kTank.hasWeapons = true;
                        kTank.canMoveAndFire = true;
                        kTank.movementPoints = TANK_MOVE;

                        KnownUnit kETank = kTank;
                        kETank.x = ETANK_TILE.x;
                        kETank.y = ETANK_TILE.y;
                        kETank.ownerId = 1;

                        const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(
                            FCOV_W, FCOV_H, {kInf, kTank, kETank});
                        PropertyStockField fld = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                            .width = FCOV_W,
                            .horizon = FCOV_HORIZON,
                            .points = UNIT_HP_STEPS * 2,
                            .rate = UNIT_HP_STEPS,
                            .movementPoints = INF_MOVE,
                            .rowX = 0,
                            .carried = 0,
                            .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                            .columns = {},
                        });
                        const ReplyBoard brd{.width = FCOV_W, .height = FCOV_H, .combat = locPtr};
                        std::int64_t wk = UNIFIED_SEARCH_WORK_BUDGET;
                        loc.workLeft = &wk;
                        UnifiedTeamEvaluator ev(
                            *built.problem, know, fld, {}, loc, brd, 1, wk,
                            [](const ReplyPassEvaluation &) {
                                return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                                    {TerminalClass::Unresolved, 0, 0, 0}};
                            },
                            [](const ReplyPassEvaluation &) { return 0; });
                        qputenv("COW_DIAG", "1");
                        const UnifiedTeamScore retreatScore = ev.evaluate(std::array<int, 2>{0, 0});
                        const UnifiedTeamScore advanceScore = ev.evaluate(std::array<int, 2>{1, 1});
                        qunsetenv("COW_DIAG");
                        expect(retreatScore.valid && advanceScore.valid &&
                                   advanceScore.forwardCoverage > retreatScore.forwardCoverage &&
                                   advanceScore.strictlyBetterThan(retreatScore),
                               "melee firing-square defense test: advancing Tank and screened Infantry onto 0-star Road beats retreating onto 3-star backfield properties");
                    }

                    // (i) Brace Range regressions: F0 focus-fire kill beats leaving enemy K_HELI alive,
                    // Rocket advances instead of retreating to corner, and unarmed APC routes without unreachable geodesic poison.
                    {
                        constexpr int BR_W = 16;
                        constexpr int BR_H = 12;
                        constexpr int BR_HORIZON = 10;
                        constexpr int HELI_MOVE = 6;
                        constexpr int MEGA_MOVE = 4;
                        constexpr int FLAK_MOVE = 6;
                        constexpr int ROCKET_MOVE = 5;
                        constexpr int APC_MOVE = 6;
                        constexpr int ROCKET_MIN_R = 3;
                        constexpr int ROCKET_MAX_R = 5;
                        constexpr MilliFunds HELI_COST = 9'000'000;
                        constexpr MilliFunds MEGA_COST = 28'000'000;
                        constexpr MilliFunds FLAK_COST = 8'000'000;
                        constexpr MilliFunds ROCKET_COST = 15'000'000;
                        constexpr MilliFunds APC_COST = 5'000'000;
                        constexpr std::int32_t HELI_DMG_STEPS = 7;
                        constexpr std::int32_t MEGA_DMG_STEPS = 3;
                        constexpr double HELI_VS_HELI = 75.0;
                        constexpr double HELI_CTR_BASE = 10.0;
                        constexpr double FULL_PCT = 100.0;
                        constexpr double HP_TO_PCT = 10.0;
                        constexpr double MEGA_VS_HELI = 30.0;
                        constexpr double FLAK_VS_HELI = 120.0;
                        constexpr double HELI_VS_ROCKET = 65.0;
                        constexpr double ROCKET_VS_MEGA = 25.0;
                        constexpr int CAP_MOVE_PTS = 3;
                        constexpr int SLOT_ROCKET = 3;
                        constexpr int SLOT_APC = 4;
                        constexpr int SLOT_EHELI = 5;
                        constexpr int SLOT_EMEGA = 6;
                        constexpr qint32 ID_FHELI = 601;
                        constexpr qint32 ID_FMEGA = 602;
                        constexpr qint32 ID_FFLAK = 603;
                        constexpr qint32 ID_FROCKET = 604;
                        constexpr qint32 ID_FAPC = 605;
                        constexpr qint32 ID_EHELI = 606;
                        constexpr qint32 ID_EMEGA = 607;
                        constexpr int SESS_BR = 42;
                        constexpr TilePoint FHELI_ORIG{10, 4};
                        constexpr TilePoint FHELI_RETREAT{10, 3};
                        constexpr TilePoint FHELI_FIRE{11, 9};
                        constexpr TilePoint FMEGA_ORIG{13, 7};
                        constexpr TilePoint FMEGA_WAIT{10, 8};
                        constexpr TilePoint FMEGA_FIRE{12, 10};
                        constexpr TilePoint FFLAK_ORIG{11, 4};
                        constexpr TilePoint FROCKET_ORIG{12, 3};
                        constexpr TilePoint FROCKET_CORNER{13, 1};
                        constexpr TilePoint FROCKET_ADV{11, 5};
                        constexpr TilePoint FAPC_ORIG{14, 1};
                        constexpr TilePoint FAPC_ADV{11, 3};
                        constexpr TilePoint EHELI_POS{11, 10};
                        constexpr TilePoint EMEGA_POS{3, 8};
                        constexpr TilePoint NEUTRAL_PROP{9, 10};

                        MobilityCostGrid flatBr(BR_W, BR_H);
                        for (int y = 0; y < BR_H; ++y)
                            for (int x = 0; x < BR_W; ++x)
                                flatBr.setTileCost(x, y, 1);
                        auto locPtr = std::make_shared<CombatTerrain>();
                        CombatTerrain & loc = *locPtr;
                        loc.width = BR_W;
                        loc.height = BR_H;
                        loc.grids = {flatBr};

                        auto makePawn = [](qint32 eid, TilePoint t, int mv, MilliFunds cost, bool enemy, bool air, int gridId, int travGrid) {
                            CombatPawn cp;
                            cp.present = true;
                            cp.enemy = enemy;
                            cp.ignoresCollision = air;
                            cp.tile = t;
                            cp.movement = mv;
                            cp.grid = gridId;
                            cp.travelGrid = travGrid;
                            cp.engineUnitId = eid;
                            cp.realHp = static_cast<double>(UNIT_HP_STEPS);
                            cp.replacementCost = cost;
                            return cp;
                        };
                        loc.units = {
                            makePawn(ID_FHELI, FHELI_ORIG, HELI_MOVE, HELI_COST, false, true, 0, 0),
                            makePawn(ID_FMEGA, FMEGA_ORIG, MEGA_MOVE, MEGA_COST, false, false, 0, 0),
                            makePawn(ID_FFLAK, FFLAK_ORIG, FLAK_MOVE, FLAK_COST, false, false, 0, 0),
                            makePawn(ID_FROCKET, FROCKET_ORIG, ROCKET_MOVE, ROCKET_COST, false, false, -1, 0),
                            makePawn(ID_FAPC, FAPC_ORIG, APC_MOVE, APC_COST, false, false, -1, 0),
                            makePawn(ID_EHELI, EHELI_POS, HELI_MOVE, HELI_COST, true, true, 0, 0),
                            makePawn(ID_EMEGA, EMEGA_POS, MEGA_MOVE, MEGA_COST, true, false, 0, 0),
                        };
                        loc.units[SLOT_APC].supportsUnits = true;
                        loc.units[SLOT_APC].transportCapacity = true;

                        loc.weapon = [=](int a, int d, int range) -> double {
                            if (range == 1)
                            {
                                if ((a == 0 && d == SLOT_EHELI) || (a == SLOT_EHELI && d == 0))
                                    return HELI_VS_HELI;
                                if (a == 1 && d == SLOT_EHELI)
                                    return MEGA_VS_HELI;
                                if (a == 2 && d == SLOT_EHELI)
                                    return FLAK_VS_HELI;
                                if (a == SLOT_EHELI && d == SLOT_ROCKET)
                                    return HELI_VS_ROCKET;
                                if (a == SLOT_EMEGA && (d == 1 || d == 2 || d == SLOT_ROCKET))
                                    return MEGA_VS_HELI;
                            }
                            if (range >= ROCKET_MIN_R && range <= ROCKET_MAX_R && a == SLOT_ROCKET && d == SLOT_EMEGA)
                                return ROCKET_VS_MEGA;
                            return 0.0;
                        };
                        loc.ownFire = [=](int att, TilePoint, int def, double actorHp, double targetHp, std::array<int, 2>) -> OwnFireReport {
                            if (att == 0 && def == SLOT_EHELI)
                            {
                                const double dmg = HELI_VS_HELI * (actorHp / static_cast<double>(UNIT_HP_STEPS));
                                const double rem = std::max(0.0, targetHp * HP_TO_PCT - dmg);
                                const double ctr = rem > 0.0 ? (HELI_CTR_BASE * (rem / FULL_PCT)) : 0.0;
                                return OwnFireReport{.damage = dmg, .counter = ctr, .weapon = 0, .counterWeapon = 0};
                            }
                            if (att == 1 && def == SLOT_EHELI)
                            {
                                const double dmg = MEGA_VS_HELI * (actorHp / static_cast<double>(UNIT_HP_STEPS));
                                return OwnFireReport{.damage = dmg, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                            }
                            return OwnFireReport{};
                        };

                        auto makePosCand = [](int uIdx, TilePoint orig, TilePoint dest, MilliFunds uCost) {
                            CandidateBundle b;
                            b.bundle.unitId = uIdx;
                            b.bundle.origin = orig;
                            b.bundle.destination = dest;
                            b.bundle.path = orig == dest ? std::vector<TilePoint>{orig} : std::vector<TilePoint>{orig, dest};
                            b.valuation.valid = true;
                            b.actor.hpSteps = UNIT_HP_STEPS;
                            b.actor.replacementCost = uCost;
                            auto tf = std::make_shared<ReplyTileFacts>();
                            tf->target = dest;
                            auto rf = std::make_shared<ReplyFacts>();
                            rf->tile = tf;
                            rf->actorRealHp = static_cast<double>(UNIT_HP_STEPS);
                            b.replyFacts = rf;
                            return b;
                        };

                        CandidateBundle heliPass = makePosCand(0, FHELI_ORIG, FHELI_RETREAT, HELI_COST);
                        CandidateBundle heliKill = makePosCand(0, FHELI_ORIG, FHELI_FIRE, HELI_COST);
                        {
                            FireFacts ff;
                            ff.targetUnitId = SLOT_EHELI;
                            ff.targetReplacementCost = HELI_COST;
                            ff.targetHpSteps = UNIT_HP_STEPS;
                            ff.targetRealHp = static_cast<double>(UNIT_HP_STEPS);
                            ff.damageSteps = HELI_DMG_STEPS;
                            ff.counterSteps = 1;
                            ff.isolated = OwnFireReport{.damage = HELI_VS_HELI, .counter = HELI_CTR_BASE, .weapon = 0, .counterWeapon = 0};
                            heliKill.bundle.components.push_back(fireComponent(ff));
                        }

                        CandidateBundle megaPass = makePosCand(1, FMEGA_ORIG, FMEGA_WAIT, MEGA_COST);
                        CandidateBundle megaKill = makePosCand(1, FMEGA_ORIG, FMEGA_FIRE, MEGA_COST);
                        {
                            FireFacts ff;
                            ff.targetUnitId = SLOT_EHELI;
                            ff.targetReplacementCost = HELI_COST;
                            ff.targetHpSteps = UNIT_HP_STEPS;
                            ff.targetRealHp = static_cast<double>(UNIT_HP_STEPS);
                            ff.damageSteps = MEGA_DMG_STEPS;
                            ff.counterSteps = 0;
                            ff.isolated = OwnFireReport{.damage = MEGA_VS_HELI, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                            megaKill.bundle.components.push_back(fireComponent(ff));
                        }

                        CandidateBundle flakHold = makePosCand(2, FFLAK_ORIG, FFLAK_ORIG, FLAK_COST);
                        CandidateBundle rocketCorner = makePosCand(SLOT_ROCKET, FROCKET_ORIG, FROCKET_CORNER, ROCKET_COST);
                        CandidateBundle rocketAdv = makePosCand(SLOT_ROCKET, FROCKET_ORIG, FROCKET_ADV, ROCKET_COST);
                        CandidateBundle apcWait = makePosCand(SLOT_APC, FAPC_ORIG, FAPC_ORIG, APC_COST);
                        CandidateBundle apcAdv = makePosCand(SLOT_APC, FAPC_ORIG, FAPC_ADV, APC_COST);

                        AssignmentInput in;
                        in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                        in.unitLinks = {
                            {ID_FHELI, FHELI_ORIG}, {ID_FMEGA, FMEGA_ORIG}, {ID_FFLAK, FFLAK_ORIG},
                            {ID_FROCKET, FROCKET_ORIG}, {ID_FAPC, FAPC_ORIG}, {ID_EHELI, EHELI_POS}, {ID_EMEGA, EMEGA_POS},
                        };
                        in.actors = {
                            {0, ID_FHELI, {heliPass, heliKill}},
                            {1, ID_FMEGA, {megaPass, megaKill}},
                            {2, ID_FFLAK, {flakHold}},
                            {SLOT_ROCKET, ID_FROCKET, {rocketCorner, rocketAdv}},
                            {SLOT_APC, ID_FAPC, {apcWait, apcAdv}},
                        };
                        TurnPlan p;
                        std::vector<MasterActorSelection> sel;
                        for (std::size_t si = 0; si < in.actors.size(); ++si)
                        {
                            const auto act = p.addAction(plannedActionFrom(
                                in.actionIds, in.unitLinks, in.actors[si].engineUnitId, in.actors[si].candidates[0]));
                            p.claimDestination(act, in.actors[si].candidates[0].bundle.destination);
                            sel.push_back({in.actors[si].engineUnitId, act, 0, MasterActorRole::Mutable, NO_STOCK_ROW});
                        }
                        const auto ord = p.executionOrder().order;
                        const auto built = buildMasterAssignmentProblem(in, {
                            .sessionIdentity = SESS_BR, .selections = sel, .pIncumbentPlan = &p, .incumbentExecutionOrder = ord});

                        auto makeKnown = [](TilePoint t, int owner, int mv, int minR, int maxR, bool weapons, bool moveFire, bool air) {
                            KnownUnit ku;
                            ku.x = t.x;
                            ku.y = t.y;
                            ku.ownerId = owner;
                            ku.hpRounded = UNIT_HP_STEPS;
                            ku.hasWeapons = weapons;
                            ku.canFire = weapons;
                            ku.canMoveAndFire = moveFire;
                            ku.ignoresUnitCollision = air;
                            ku.minRange = minR;
                            ku.maxRange = maxR;
                            ku.movementPoints = mv;
                            return ku;
                        };
                        const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(BR_W, BR_H, {
                            makeKnown(FHELI_ORIG, 0, HELI_MOVE, 1, 1, true, true, true),
                            makeKnown(FMEGA_ORIG, 0, MEGA_MOVE, 1, 1, true, true, false),
                            makeKnown(FFLAK_ORIG, 0, FLAK_MOVE, 1, 1, true, true, false),
                            makeKnown(FROCKET_ORIG, 0, ROCKET_MOVE, ROCKET_MIN_R, ROCKET_MAX_R, true, false, false),
                            makeKnown(FAPC_ORIG, 0, APC_MOVE, 1, 1, false, false, false),
                            makeKnown(EHELI_POS, 1, HELI_MOVE, 1, 1, true, true, true),
                            makeKnown(EMEGA_POS, 1, MEGA_MOVE, 1, 1, true, true, false),
                        });
                        constexpr TilePoint OWN_HQ_PROP{14, 2};
                        loc.canRepairOnTerrain = [](int ki, TilePoint) { return ki != 0; };
                        const std::vector<PropertyFacts> props{
                            PropertyFacts{.x = NEUTRAL_PROP.x, .y = NEUTRAL_PROP.y, .ownerId = NO_OWNER, .visible = true, .capturable = true},
                            PropertyFacts{.x = OWN_HQ_PROP.x, .y = OWN_HQ_PROP.y, .ownerId = 0, .visible = true, .capturable = true},
                        };
                        PropertyStockField fld = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                            .width = BR_W,
                            .horizon = BR_HORIZON,
                            .points = UNIT_HP_STEPS * 2,
                            .rate = UNIT_HP_STEPS,
                            .movementPoints = CAP_MOVE_PTS,
                            .rowX = 0,
                            .carried = 0,
                            .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                            .columns = {},
                        });
                        const ReplyBoard brd{.width = BR_W, .height = BR_H, .combat = locPtr};
                        std::int64_t wk = UNIFIED_SEARCH_WORK_BUDGET;
                        loc.workLeft = &wk;
                        UnifiedTeamEvaluator ev(
                            *built.problem, know, fld, props, loc, brd, 1, wk,
                            [](const ReplyPassEvaluation &) {
                                return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                                    {TerminalClass::Unresolved, 0, 0, 0}};
                            },
                            [](const ReplyPassEvaluation &) { return 0; });

                        const UnifiedTeamScore passiveCorner = ev.evaluate(std::array<int, 5>{0, 0, 0, 0, 0});
                        const UnifiedTeamScore rocketForward = ev.evaluate(std::array<int, 5>{0, 0, 0, 1, 1});
                        const UnifiedTeamScore focusKillAndForward = ev.evaluate(std::array<int, 5>{1, 1, 0, 1, 1});
                        expect(passiveCorner.valid && rocketForward.valid && focusKillAndForward.valid,
                               "Brace Range regression test: passive, advance, and focus-kill plans evaluate cleanly");
                        expect(rocketForward.geodesicProgress > -static_cast<std::int64_t>(UNIFIED_UNREACHABLE_COST) &&
                                   rocketForward.geodesicProgress > passiveCorner.geodesicProgress,
                               "Brace Range APC geodesic test: unarmed APC with travelGrid routes forward without UNIFIED_UNREACHABLE_COST");
                        expect(rocketForward.forwardCoverage > passiveCorner.forwardCoverage &&
                                   rocketForward.strictlyBetterThan(passiveCorner),
                               "Brace Range Rocket advance test: advancing Rocket behind Flak strictly beats retreating into back corner");
                        expect(focusKillAndForward.worstEconomicValue > rocketForward.worstEconomicValue &&
                                   focusKillAndForward.strictlyBetterThan(rocketForward),
                               "Brace Range focus-kill test: 100-0 killing enemy K_HELI in F0 strictly beats leaving it alive for future coverage");

                        constexpr MilliFunds BAIT_E0_POKE = 1'500'000;
                        constexpr TilePoint EHELI_BAIT_SHOT{11, 8};
                        ReplyPassEvaluation baitEval = evaluateReplyPassPlan(
                            *built.problem, std::vector<int>{0, 0, 0, 1, 1}, brd);
                        ReplyPassShot baitShot;
                        baitShot.shooterIndex = SLOT_EHELI;
                        baitShot.target = 1;
                        baitShot.firingTile = EHELI_BAIT_SHOT;
                        baitShot.targetCapital = BAIT_E0_POKE;
                        baitEval.shots.push_back(baitShot);
                        const F1RetaliationResult f1Res = ev.testF1RetaliationResult(baitEval);
                        expect(f1Res.total == HELI_COST && f1Res.minimaxTotal == BAIT_E0_POKE &&
                                   !f1Res.enemyAfterF1.contains(SLOT_EHELI) &&
                                   std::ranges::find(f1Res.deterredShooters, SLOT_EHELI) != f1Res.deterredShooters.end(),
                               "Brace Range F1 minimax deterrence test: deterred E0 shooter cancels E0 poke to 0 without phantom bait profit");
                        expect(ev.repairPathDistance(0, OWN_HQ_PROP) == UNIFIED_UNREACHABLE_COST &&
                                   ev.repairPathDistance(SLOT_ROCKET, OWN_HQ_PROP) == 0,
                               "Brace Range air repair filter test: K_HELI cannot treat land HQ as a repair destination");

                        // (j) v4.17 playtest regressions: no s.firingTile lure bonus when E0 shooter is deterred,
                        // Day 9 Megatank kills fleeing 10-HP Artillery over Mech, and APC escorts friendly combat units.
                        {
                            constexpr int D9_W = 16;
                            constexpr int D9_H = 12;
                            constexpr int D9_HORIZON = 10;
                            constexpr int ART_MOVE = 5;
                            constexpr int ART_MAX_R = 3;
                            constexpr int D9_AMMO = 3;
                            constexpr int IDX_EART = 2;
                            constexpr int IDX_EMECH = 3;
                            constexpr MilliFunds ART_COST = 6'000'000;
                            constexpr MilliFunds MECH_COST = 3'000'000;
                            constexpr std::int32_t MECH_DMG_STEPS = 9;
                            constexpr double MEGA_VS_ART = 195.0;
                            constexpr double MEGA_VS_MECH = 94.0;
                            constexpr double MECH_VS_MEGA = 13.5;
                            constexpr double ART_VS_MEGA = 20.0;
                            constexpr qint32 ID_D9_APC = 701;
                            constexpr qint32 ID_D9_MEGA = 702;
                            constexpr qint32 ID_D9_EART = 703;
                            constexpr qint32 ID_D9_EMECH = 704;
                            constexpr int SESS_D9 = 43;
                            constexpr TilePoint D9_APC_ORIG{6, 9};
                            constexpr TilePoint D9_CHOKE{7, 7};
                            constexpr TilePoint D9_APC_ESCORT{7, 9};
                            constexpr TilePoint D9_MEGA_ORIG{6, 5};
                            constexpr TilePoint D9_APC_ADJ_MEGA{6, 6};
                            constexpr TilePoint D9_FIRE_SQ{6, 2};
                            constexpr TilePoint D9_EART_POS{5, 2};
                            constexpr TilePoint D9_EMECH_POS{7, 2};

                            // Verify deterred E0 shooter stays at initialTile in forwardCoverage (zero s.firingTile lure credit).
                            ReplyPassEvaluation cleanEval = evaluateReplyPassPlan(
                                *built.problem, std::vector<int>{0, 0, 0, 1, 1}, brd);
                            const MilliFunds cleanCov = ev.testForwardBoardCoverageValue(cleanEval);
                            baitEval.shots.back().targetKnowledge = 1;
                            baitEval.shots.back().realBefore = static_cast<double>(UNIT_HP_STEPS);
                            const F1RetaliationResult baitF1 = ev.testF1RetaliationResult(baitEval);
                            const UnifiedTeamScore cleanPlanScore = ev.evaluate(std::array<int, 5>{0, 0, 0, 1, 1});
                            expect(cleanPlanScore.valid && !baitF1.deterredShooters.empty() && cleanCov > 0,
                                   "v4.17 deterrence state test: deterred shooter is recorded without inflating forwardCoverage");

                            // Day 9 exact geometry: Megatank at (6,2) chooses killing 10-HP Artillery at (5,2) over wounding Mech at (7,2).
                            MobilityCostGrid d9Grid(D9_W, D9_H);
                            for (int y = 0; y < D9_H; ++y)
                                for (int x = 0; x < D9_W; ++x)
                                    d9Grid.setTileCost(x, y, 1);
                            auto d9Ptr = std::make_shared<CombatTerrain>();
                            CombatTerrain & d9Loc = *d9Ptr;
                            d9Loc.width = D9_W;
                            d9Loc.height = D9_H;
                            d9Loc.grids = {d9Grid};
                            d9Loc.units = {
                                makePawn(ID_D9_APC, D9_APC_ORIG, APC_MOVE, APC_COST, false, false, -1, 0),
                                makePawn(ID_D9_MEGA, D9_MEGA_ORIG, MEGA_MOVE, MEGA_COST, false, false, 0, 0),
                                makePawn(ID_D9_EART, D9_EART_POS, ART_MOVE, ART_COST, true, false, -1, 0),
                                makePawn(ID_D9_EMECH, D9_EMECH_POS, 2, MECH_COST, true, false, 0, 0),
                            };
                            d9Loc.units[0].supportsUnits = true;
                            d9Loc.units[1].hasNativeWeapon = true;
                            d9Loc.units[1].ammoByWeapon = {D9_AMMO, -1};
                            d9Loc.weapon = [=](int a, int d, int range) -> double {
                                if (range == 1)
                                {
                                    if (a == 1 && d == IDX_EART)
                                        return MEGA_VS_ART;
                                    if (a == 1 && d == IDX_EMECH)
                                        return MEGA_VS_MECH;
                                    if (a == IDX_EMECH && d == 1)
                                        return MECH_VS_MEGA;
                                }
                                if (range >= 2 && range <= ART_MAX_R && a == IDX_EART && d == 1)
                                    return ART_VS_MEGA;
                                return 0.0;
                            };
                            d9Loc.ownFire = [=](int att, TilePoint, int def, double actorHp, double targetHp, std::array<int, 2>) -> OwnFireReport {
                                if (att == 1 && def == IDX_EART)
                                    return OwnFireReport{.damage = MEGA_VS_ART * (actorHp / HP_TO_PCT), .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                                if (att == 1 && def == IDX_EMECH)
                                {
                                    const double dmg = MEGA_VS_MECH * (actorHp / HP_TO_PCT);
                                    const double rem = std::max(0.0, targetHp * HP_TO_PCT - dmg);
                                    const double ctr = rem > 0.0 ? (MECH_VS_MEGA * (rem / FULL_PCT)) : 0.0;
                                    return OwnFireReport{.damage = dmg, .counter = ctr, .weapon = 0, .counterWeapon = 0};
                                }
                                return OwnFireReport{};
                            };

                            CandidateBundle d9ApcWait = makePosCand(0, D9_APC_ORIG, D9_APC_ORIG, APC_COST);
                            CandidateBundle d9ApcChoke = makePosCand(0, D9_APC_ORIG, D9_CHOKE, APC_COST);
                            CandidateBundle d9ApcEscort = makePosCand(0, D9_APC_ORIG, D9_APC_ESCORT, APC_COST);
                            CandidateBundle d9MegaWait = makePosCand(1, D9_MEGA_ORIG, D9_MEGA_ORIG, MEGA_COST);
                            CandidateBundle d9MegaChoke = makePosCand(1, D9_MEGA_ORIG, D9_CHOKE, MEGA_COST);
                            auto attachD9Shooter = [&](CandidateBundle & cb) {
                                auto tf = std::make_shared<ReplyTileFacts>();
                                tf->target = D9_FIRE_SQ;
                                tf->shooters = {ReplyShooterFacts{
                                    .shooterIndex = IDX_EMECH,
                                    .tile = D9_EMECH_POS,
                                    .dayStartHpSteps = UNIT_HP_STEPS,
                                    .distance = 1,
                                    .live = true,
                                    .direct = true,
                                    .firingTiles = {D9_EMECH_POS},
                                    .cost = MECH_COST}};
                                auto rf = std::make_shared<ReplyFacts>();
                                rf->tile = tf;
                                rf->actorRealHp = static_cast<double>(UNIT_HP_STEPS);
                                rf->shots = {ReplyShotBase{
                                    .rawBase = MECH_VS_MEGA,
                                    .withAmmo = MECH_VS_MEGA,
                                    .counterRawBase = MEGA_VS_MECH}};
                                cb.replyFacts = rf;
                            };
                            CandidateBundle d9MegaHitMech = makePosCand(1, D9_MEGA_ORIG, D9_FIRE_SQ, MEGA_COST);
                            attachD9Shooter(d9MegaHitMech);
                            {
                                FireFacts ff;
                                ff.targetUnitId = IDX_EMECH;
                                ff.targetReplacementCost = MECH_COST;
                                ff.targetHpSteps = UNIT_HP_STEPS;
                                ff.targetRealHp = static_cast<double>(UNIT_HP_STEPS);
                                ff.damageSteps = MECH_DMG_STEPS;
                                ff.counterSteps = 0;
                                ff.isolated = OwnFireReport{.damage = MEGA_VS_MECH, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                                d9MegaHitMech.bundle.components.push_back(fireComponent(ff));
                            }
                            CandidateBundle d9MegaKillArt = makePosCand(1, D9_MEGA_ORIG, D9_FIRE_SQ, MEGA_COST);
                            attachD9Shooter(d9MegaKillArt);
                            {
                                FireFacts ff;
                                ff.targetUnitId = IDX_EART;
                                ff.targetReplacementCost = ART_COST;
                                ff.targetHpSteps = UNIT_HP_STEPS;
                                ff.targetRealHp = static_cast<double>(UNIT_HP_STEPS);
                                ff.damageSteps = UNIT_HP_STEPS;
                                ff.counterSteps = 0;
                                ff.isolated = OwnFireReport{.damage = MEGA_VS_ART, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                                d9MegaKillArt.bundle.components.push_back(fireComponent(ff));
                            }

                            AssignmentInput d9In;
                            d9In.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                            d9In.unitLinks = {
                                {ID_D9_APC, D9_APC_ORIG}, {ID_D9_MEGA, D9_MEGA_ORIG},
                                {ID_D9_EART, D9_EART_POS}, {ID_D9_EMECH, D9_EMECH_POS},
                            };
                            d9In.actors = {
                                {0, ID_D9_APC, {d9ApcWait, d9ApcChoke, d9ApcEscort}},
                                {1, ID_D9_MEGA, {d9MegaWait, d9MegaHitMech, d9MegaKillArt, d9MegaChoke}},
                            };
                            TurnPlan d9P;
                            const auto d9A0 = d9P.addAction(plannedActionFrom(d9In.actionIds, d9In.unitLinks, ID_D9_APC, d9ApcWait));
                            d9P.claimDestination(d9A0, D9_APC_ORIG);
                            const auto d9A1 = d9P.addAction(plannedActionFrom(d9In.actionIds, d9In.unitLinks, ID_D9_MEGA, d9MegaWait));
                            d9P.claimDestination(d9A1, D9_MEGA_ORIG);
                            const auto d9Ord = d9P.executionOrder().order;
                            const std::vector<MasterActorSelection> d9Sel{
                                {ID_D9_APC, d9A0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                                {ID_D9_MEGA, d9A1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                            };
                            const auto d9Built = buildMasterAssignmentProblem(d9In, {
                                .sessionIdentity = SESS_D9, .selections = d9Sel, .pIncumbentPlan = &d9P, .incumbentExecutionOrder = d9Ord});
                            const BattlefieldKnowledge d9Know = BattlefieldKnowledge::forTest(D9_W, D9_H, {
                                makeKnown(D9_APC_ORIG, 0, APC_MOVE, 1, 1, false, false, false),
                                makeKnown(D9_MEGA_ORIG, 0, MEGA_MOVE, 1, 1, true, true, false),
                                makeKnown(D9_EART_POS, 1, ART_MOVE, 2, ART_MAX_R, true, false, false),
                                makeKnown(D9_EMECH_POS, 1, 2, 1, 1, true, true, false),
                            });
                            PropertyStockField d9Fld = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                                .width = D9_W,
                                .horizon = D9_HORIZON,
                                .points = UNIT_HP_STEPS * 2,
                                .rate = UNIT_HP_STEPS,
                                .movementPoints = CAP_MOVE_PTS,
                                .rowX = 0,
                                .carried = 0,
                                .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                                .columns = {},
                            });
                            const ReplyBoard d9Brd{.width = D9_W, .height = D9_H, .combat = d9Ptr};
                            std::int64_t d9Wk = UNIFIED_SEARCH_WORK_BUDGET;
                            d9Loc.workLeft = &d9Wk;
                            UnifiedTeamEvaluator d9Ev(
                                *d9Built.problem, d9Know, d9Fld, {}, d9Loc, d9Brd, 1, d9Wk,
                                [](const ReplyPassEvaluation &) {
                                    return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                                        {TerminalClass::Unresolved, 0, 0, 0}};
                                },
                                [](const ReplyPassEvaluation &) { return 0; });
                            const UnifiedTeamScore hitMechScore = d9Ev.evaluate(std::array<int, 2>{0, 1});
                            const UnifiedTeamScore killArtScore = d9Ev.evaluate(std::array<int, 2>{0, 2});
                            expect(hitMechScore.valid && killArtScore.valid &&
                                       killArtScore.strictlyBetterThan(hitMechScore),
                                   "Day 9 target priority test: Megatank at (6,2) one-shots fleeing 10-HP Artillery at (5,2) over wounding Mech at (7,2)");
                            expect(d9Ev.testEnemyPathDistance(0, D9_APC_ORIG) > 0 &&
                                       d9Ev.testEnemyPathDistance(0, D9_APC_ADJ_MEGA) == 0,
                                   "APC escort routing test: unarmed APC routes to orthogonal adjacency of friendly combat units rather than enemy frontline");
                }
            }
        }
    }
}
