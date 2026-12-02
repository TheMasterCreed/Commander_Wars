#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O1,no-var-tracking,no-var-tracking-assignments")
#endif
#include "tests/coordinator_ai/unifiedteamvalue_common.h"
#include <chrono>

namespace V511RegressionTests
{
    using namespace Coordinator;
    using UnifiedTeamValueTests::ExpectFn;
    using UnifiedTeamValueTests::makeAvTmpl;
    using UnifiedTeamValueTests::makeKnown;
    using UnifiedTeamValueTests::makePawn;
    using UnifiedTeamValueTests::makePosCand;

    namespace
    {
        static constexpr int HORIZON_STD = 10, CAP_POINTS = 20, CAP_FULL = 10, CAP_HALF = 5;
        static constexpr int MP_INF = 3, MP_ARTY = 5, MP_HTANK = 5, MP_TANK = 6, MP_HELI = 6, MP_SUB = 6, MP_BOAT = 7;
        static constexpr int ARTY_MIN_R = 2, ARTY_MAX_R = 3, BSHIP_MIN_R = 2, BSHIP_MAX_R = 6, IDX_3 = 3, IDX_4 = 4;
        static constexpr qint32 RAW_INC = 1000;
        static constexpr MilliFunds INC_CITY = 1'000'000, COST_INF = 1'000'000, COST_HELI = 5'000'000;
        static constexpr MilliFunds COST_ARTY = 6'000'000, COST_TANK = 7'000'000, COST_BOAT = 7'500'000;
        static constexpr MilliFunds COST_LANDER = 12'000'000, COST_HTANK = 16'000'000, COST_SUB = 20'000'000, COST_BSHIP = 28'000'000;
        static constexpr std::int64_t TEST_WORK = 20'000'000;

        MobilityCostGrid makeGrid(int w, int h, const std::function<int(int, int)> & fn)
        {
            MobilityCostGrid g(w, h);
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x)
                    g.setTileCost(x, y, fn(x, y));
            return g;
        }

        PropertyStockField makeEmptyField(int w)
        {
            return PropertyStockDiagnosticFixture::line({.width = w, .horizon = HORIZON_STD, .points = CAP_POINTS, .rate = CAP_FULL,
                .movementPoints = MP_INF, .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {}});
        }

        PropertyFacts makeProp(int x, int y, qint32 owner, bool prod = false, ObjectiveKind obj = ObjectiveKind::None, const char * uid = nullptr)
        {
            PropertyFacts p;
            p.x = x; p.y = y; p.ownerId = owner; p.visible = true;
            p.baseIncome = RAW_INC; p.incomePerTurn = RAW_INC; p.rawIncomePerTurn = RAW_INC;
            p.capturable = true; p.objective = obj; p.canProduce = prod;
            if (uid != nullptr) p.productionList = {QString::fromLatin1(uid)};
            return p;
        }

        UnifiedHqRankFn neutralHqFn()
        {
            return [](const ReplyPassEvaluation &) {
                return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{{TerminalClass::Unresolved, 0, 0, 0}};
            };
        }

        UnifiedBuildSlotsFn zeroSlotsFn() { return [](const ReplyPassEvaluation &) { return 0; }; }

        auto buildProb(std::uint64_t sess, const std::vector<KnownUnitLink> & links,
                       std::vector<AssignmentActor> actors, std::vector<std::int32_t> stockRows)
        {
            AssignmentInput in;
            in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            in.unitLinks = links; in.actors = std::move(actors);
            TurnPlan plan; std::vector<MasterActorSelection> sel;
            for (std::size_t i = 0; i < in.actors.size(); ++i)
            {
                const auto & a = in.actors[i];
                const auto actId = plan.addAction(plannedActionFrom(in.actionIds, in.unitLinks, a.engineUnitId, a.candidates.front()));
                plan.claimDestination(actId, a.candidates.front().bundle.destination);
                if (const auto * c = singleComponentOf(a.candidates.front().bundle); c != nullptr && c->kind == ComponentKind::Capture)
                    plan.claimCapture(actId, a.candidates.front().bundle.destination);
                sel.push_back({a.engineUnitId, actId, 0, MasterActorRole::Mutable, stockRows[i]});
            }
            const auto order = plan.executionOrder().order;
            return buildMasterAssignmentProblem(in, {.sessionIdentity = sess, .selections = sel, .pIncumbentPlan = &plan, .incumbentExecutionOrder = order});
        }

        ReplyBoard mkBoard(int w, int h, const std::shared_ptr<CombatTerrain> & loc)
        {
            ReplyBoard b; b.width = w; b.height = h; b.combat = loc; return b;
        }

        void testTurnSteppedMovementPhysics(ExpectFn expect)
        {
            // Non-carryover leftover MP across forest/mountain: 1 turn (3 MP) state=3 < 2 turns (2+2 MP) state=5.
            {
                static constexpr int W = 5, H = 3, DEST_X = 3, RING_X = 4, ST_ONE = 3, ST_TWO = 5;
                static constexpr qint32 ID_INF = 6201; static constexpr std::uint64_t SESS = 6200;
                auto loc = std::make_shared<CombatTerrain>(); loc->width = W; loc->height = H;
                loc->grids = {makeGrid(W, H, [](int x, int y) { return y == 1 ? -1 : ((y == 2 && (x == 1 || x == 2)) ? 2 : 1); })};
                auto pInf = makePawn(ID_INF, {0, 2}, MP_INF, COST_INF, false, false, 0, 0); pInf.capper = true; loc->units = {pInf};
                const auto k = BattlefieldKnowledge::forTest(W, H, {makeKnown({0, 2}, 0, MP_INF, 1, 1, true, true, false)});
                const std::vector<PropertyFacts> props{makeProp(DEST_X, 0, NO_OWNER), makeProp(2, 2, NO_OWNER)};
                const auto field = makeEmptyField(W);
                const auto built = buildProb(SESS, {{ID_INF, {0, 2}}}, {{0, ID_INF, {makePosCand(0, {0, 2}, {0, 2}, COST_INF)}}}, {NO_STOCK_ROW});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                const int st1 = ev.unitTurnSteppedState(0, {0, 0}, {DEST_X, 0}, MP_INF, false);
                const int st2 = ev.unitTurnSteppedState(0, {0, 2}, {2, 2}, MP_INF, false);
                const int r1 = ev.unitAttackRingTurnSteppedState(0, {0, 0}, {RING_X, 0}, MP_INF, 1, 1);
                const int r2 = ev.unitAttackRingTurnSteppedState(0, {0, 2}, {DEST_X, 2}, MP_INF, 1, 1);
                expect(st1 == ST_ONE && st2 == ST_TWO && st1 < st2 && r1 < r2,
                       "v5.11(a): turn-quantized state honors leftover-MP non-carryover over raw additive cost");
            }
            // Shoal-blocked naval warship takes navigable sea lane to escort transport (never Manhattan).
            {
                static constexpr int W = 8, H = 5, SHOAL_X = 3, SEA_MAX = 5, LAND_MIN = 6, LANE_Y = 4;
                static constexpr qint32 ID_SUB = 6501, ID_BOAT = 6502, ID_EN = 6503; static constexpr std::uint64_t SESS = 6500;
                auto loc = std::make_shared<CombatTerrain>(); loc->width = W; loc->height = H;
                loc->grids = {makeGrid(W, H, [](int x, int) { return x >= LAND_MIN ? 1 : -1; }),
                              makeGrid(W, H, [](int x, int y) { return (x <= SEA_MAX && !(x == SHOAL_X && y < LANE_Y)) ? 1 : -1; })};
                auto pSub = makePawn(ID_SUB, {1, 1}, MP_SUB, COST_SUB, false, false, 1, 1); pSub.unitType = GameEnums::UnitType_Naval;
                auto pBoat = makePawn(ID_BOAT, {SEA_MAX, 1}, MP_BOAT, COST_BOAT, false, false, 1, 1);
                pBoat.hasNativeWeapon = false; pBoat.transportCapacity = true; pBoat.loadingPlace = 2; pBoat.unitType = GameEnums::UnitType_Naval;
                loc->units = {pSub, pBoat, makePawn(ID_EN, {W - 1, 1}, MP_TANK, COST_TANK, true, false, 0, 0)};
                loc->weapon = [](int, int, int) { return 0.0; };
                const auto k = BattlefieldKnowledge::forTest(W, H, {makeKnown({1, 1}, 0, MP_SUB, 1, 1, true, true, false),
                    makeKnown({SEA_MAX, 1}, 0, MP_BOAT, 1, 1, false, true, false), makeKnown({W - 1, 1}, 1, MP_TANK, 1, 1, true, true, false)});
                const std::vector<PropertyFacts> props; const auto field = makeEmptyField(W);
                const auto built = buildProb(SESS, {{ID_SUB, {1, 1}}, {ID_BOAT, {SEA_MAX, 1}}, {ID_EN, {W - 1, 1}}},
                    {{0, ID_SUB, {makePosCand(0, {1, 1}, {2, 1}, COST_SUB), makePosCand(0, {1, 1}, {1, LANE_Y}, COST_SUB)}},
                     {1, ID_BOAT, {makePosCand(1, {SEA_MAX, 1}, {SEA_MAX, 1}, COST_BOAT)}}}, {NO_STOCK_ROW, NO_STOCK_ROW});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                const std::array<int, 2> deadEnd{0, 0}, seaLane{1, 0};
                expect(ev.computeGeodesicProgress(seaLane) > ev.computeGeodesicProgress(deadEnd),
                       "v5.11(a): shoal-blocked naval warship takes navigable sea lane to escort transport");
            }
            // Untransportable unit stays unreachable; empty air transport stages by live compatible passenger.
            {
                static constexpr int W = 10, H = 5, INF_X = 5, STAGE_X = 4, PROP_X = 9;
                static constexpr qint32 ID_HELI = 6101, ID_INF = 6102, ID_ARTY = 6103; static constexpr std::uint64_t SESS = 6100;
                auto loc = std::make_shared<CombatTerrain>(); loc->width = W; loc->height = H;
                loc->grids = {makeGrid(W, H, [](int, int) { return 1; }), makeGrid(W, H, [](int, int) { return 1; })};
                auto pHeli = makePawn(ID_HELI, {0, 0}, MP_HELI, COST_HELI, false, true, 1, 1);
                pHeli.hasNativeWeapon = false; pHeli.transportCapacity = true; pHeli.loadingPlace = 1; pHeli.compatiblePassengerKis = {1};
                auto pInf = makePawn(ID_INF, {INF_X, 2}, MP_INF, COST_INF, false, false, 0, 0); pInf.capper = true;
                loc->units = {pHeli, pInf, makePawn(ID_ARTY, {2, 2}, MP_ARTY, COST_ARTY, false, false, 0, 0)};
                const auto k = BattlefieldKnowledge::forTest(W, H, {makeKnown({0, 0}, 0, MP_HELI, 1, 1, false, true, true),
                    makeKnown({INF_X, 2}, 0, MP_INF, 1, 1, true, true, false), makeKnown({2, 2}, 0, MP_ARTY, ARTY_MIN_R, ARTY_MAX_R, true, false, false)});
                const std::vector<PropertyFacts> props{makeProp(PROP_X, 2, NO_OWNER)}; const auto field = makeEmptyField(W);
                const auto built = buildProb(SESS, {{ID_HELI, {0, 0}}, {ID_INF, {INF_X, 2}}, {ID_ARTY, {2, 2}}},
                    {{0, ID_HELI, {makePosCand(0, {0, 0}, {0, 0}, COST_HELI), makePosCand(0, {0, 0}, {STAGE_X, 2}, COST_HELI)}},
                     {1, ID_INF, {makePosCand(1, {INF_X, 2}, {INF_X, 2}, COST_INF)}}, {2, ID_ARTY, {makePosCand(2, {2, 2}, {2, 2}, COST_ARTY)}}},
                    {NO_STOCK_ROW, NO_STOCK_ROW, NO_STOCK_ROW});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                expect(ev.transportObjectivePathDistance(2, {2, 2}, false) == UNIFIED_UNREACHABLE_COST &&
                           ev.transportObjectivePathDistance(0, {STAGE_X, 2}, false) == 0 && ev.transportObjectivePathDistance(0, {0, 0}, false) > 0,
                       "v5.11(a): untransportable unit stays unreachable and empty air transport stages by live passenger");
            }
        }

        void testChokepointWallCoverAndPullback(ExpectFn expect)
        {
            // Dynamic !ignoresCollision blocker wall delays E1 overmatch while ignoresCollision passes through.
            {
                static constexpr int W = 7, H = 3, EN_X = 4; static constexpr double EN_DMG = 90.0, CHIP_DMG = 5.0;
                static constexpr qint32 ID_A = 6301, ID_W0 = 6302, ID_W1 = 6303, ID_W2 = 6304, ID_EN = 6305; static constexpr std::uint64_t SESS = 6300;
                auto runWall = [&](bool passThru) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>(); loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    loc->units = {makePawn(ID_A, {0, 1}, MP_ARTY, COST_ARTY, false, false, 0, 0), makePawn(ID_W0, {2, 0}, MP_INF, COST_INF, false, false, 0, 0),
                                  makePawn(ID_W1, {2, 1}, MP_INF, COST_INF, false, false, 0, 0), makePawn(ID_W2, {2, 2}, MP_INF, COST_INF, false, false, 0, 0),
                                  makePawn(ID_EN, {EN_X, 1}, MP_TANK, COST_TANK, true, passThru, 0, 0)};
                    loc->weapon = [](int a, int d, int dist) {
                        return (a == IDX_4 && d == 0 && dist == 1) ? EN_DMG : ((a == 0 && d == IDX_4 && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R) ? CHIP_DMG : 0.0);
                    };
                    const auto k = BattlefieldKnowledge::forTest(W, H, {
                        makeKnown({0, 1}, 0, MP_ARTY, ARTY_MIN_R, ARTY_MAX_R, true, false, false), makeKnown({2, 0}, 0, MP_INF, 1, 1, true, true, false),
                        makeKnown({2, 1}, 0, MP_INF, 1, 1, true, true, false), makeKnown({2, 2}, 0, MP_INF, 1, 1, true, true, false),
                        makeKnown({EN_X, 1}, 1, MP_TANK, 1, 1, true, true, passThru)});
                    const std::vector<PropertyFacts> props; const auto field = makeEmptyField(W);
                    const auto built = buildProb(SESS, {{ID_A, {0, 1}}, {ID_W0, {2, 0}}, {ID_W1, {2, 1}}, {ID_W2, {2, 2}}, {ID_EN, {EN_X, 1}}},
                        {{0, ID_A, {makePosCand(0, {0, 1}, {0, 1}, COST_ARTY)}}, {1, ID_W0, {makePosCand(1, {2, 0}, {2, 0}, COST_INF)}},
                         {2, ID_W1, {makePosCand(2, {2, 1}, {2, 1}, COST_INF)}}, {IDX_3, ID_W2, {makePosCand(IDX_3, {2, 2}, {2, 2}, COST_INF)}}},
                        {NO_STOCK_ROW, NO_STOCK_ROW, NO_STOCK_ROW, NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const std::array<int, IDX_4> ch{0, 0, 0, 0}; return ev.evaluate(ch).forwardCoverage;
                };
                expect(runWall(false) > runWall(true), "v5.11(b): sealed friendly blocker wall honors dynamic ignoresCollision on E1 overmatch");
            }
            // Kanbei Arrives! F1 pullback parity to covered fallback tile (eFt >= 2, u.move >= enemy.move) and cumulative 2-unit cover battery.
            {
                static constexpr int W = 15, H = 3, HT_X = 6, E1_X = 13, RKT_MIN_R = 3, RKT_MAX_R = 5, BW = 8, BH = 5, BAIT_X = 3, BEN_X = 5;
                static constexpr double EN_VS_HT = 75.0, HT_VS_EN = 35.0, RKT_VS_EN = 85.0, EN_VS_TANK = 85.0, ARTY_VS_EN = 30.0;
                static constexpr qint32 ID_HT = 6801, ID_RKT = 6804, ID_E1 = 6802, ID_B = 6821, ID_C1 = 6822, ID_C2 = 6823, ID_EN = 6824;
                static constexpr std::uint64_t SESS_PB = 6800, SESS_BAT = 6820;
                const std::vector<PropertyFacts> props;
                auto runPb = [&](bool withRkt) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>(); loc->width = W; loc->height = H; loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    const int enKi = withRkt ? 2 : 1;
                    loc->units = {makePawn(ID_HT, {HT_X, 1}, MP_HTANK, COST_HTANK, false, false, 0, 0)};
                    std::vector<KnownUnit> ks{makeKnown({HT_X, 1}, 0, MP_HTANK, 1, 1, true, true, false)};
                    std::vector<KnownUnitLink> links{{ID_HT, {HT_X, 1}}}; std::vector<std::int32_t> sRows{NO_STOCK_ROW};
                    std::vector<AssignmentActor> actors{{0, ID_HT, {makePosCand(0, {HT_X, 1}, {HT_X, 1}, COST_HTANK)}}};
                    if (withRkt) {
                        loc->units.push_back(makePawn(ID_RKT, {0, 1}, 1, COST_HTANK, false, false, 0, 0));
                        ks.push_back(makeKnown({0, 1}, 0, 1, RKT_MIN_R, RKT_MAX_R, true, false, false));
                        links.push_back({ID_RKT, {0, 1}}); actors.push_back({1, ID_RKT, {makePosCand(1, {0, 1}, {0, 1}, COST_HTANK)}}); sRows.push_back(NO_STOCK_ROW);
                    }
                    loc->units.push_back(makePawn(ID_E1, {E1_X, 1}, MP_HTANK, COST_HTANK, true, false, 0, 0));
                    ks.push_back(makeKnown({E1_X, 1}, 1, MP_HTANK, 1, 1, true, true, false)); links.push_back({ID_E1, {E1_X, 1}});
                    loc->weapon = [withRkt, enKi](int a, int d, int dist) {
                        if (withRkt && a == 1 && d == enKi && dist >= RKT_MIN_R && dist <= RKT_MAX_R) return RKT_VS_EN;
                        return dist != 1 ? 0.0 : ((a == enKi && d == 0) ? EN_VS_HT : ((a == 0 && d == enKi) ? HT_VS_EN : 0.0));
                    };
                    const auto k = BattlefieldKnowledge::forTest(W, H, ks); const auto field = makeEmptyField(W);
                    const auto built = buildProb(SESS_PB + (withRkt ? 1u : 0u), links, actors, sRows);
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const std::vector<int> ch(actors.size(), 0); return ev.evaluate(ch).forwardCoverage;
                };
                expect(runPb(true) >= 0 && runPb(false) < 0, "v5.11(b): mobile unit with F1 pullback parity escapes eFt>=2 threat only when unclaimed cover exists");
                auto runBattery = [&](bool twoCover) -> MilliFunds {
                    auto bLoc = std::make_shared<CombatTerrain>(); bLoc->width = BW; bLoc->height = BH; bLoc->grids = {makeGrid(BW, BH, [](int, int) { return 1; })};
                    std::vector<CombatPawn> pawns{makePawn(ID_B, {BAIT_X, 2}, MP_TANK, COST_TANK, false, false, 0, 0), makePawn(ID_C1, {BAIT_X, 0}, MP_ARTY, COST_ARTY, false, false, 0, 0)};
                    std::vector<KnownUnit> ks{makeKnown({BAIT_X, 2}, 0, MP_TANK, 1, 1, true, true, false), makeKnown({BAIT_X, 0}, 0, MP_ARTY, ARTY_MIN_R, ARTY_MAX_R, true, false, false)};
                    std::vector<KnownUnitLink> links{{ID_B, {BAIT_X, 2}}, {ID_C1, {BAIT_X, 0}}};
                    std::vector<AssignmentActor> actors{{0, ID_B, {makePosCand(0, {BAIT_X, 2}, {BAIT_X, 2}, COST_TANK)}}, {1, ID_C1, {makePosCand(1, {BAIT_X, 0}, {BAIT_X, 0}, COST_ARTY)}}};
                    std::vector<std::int32_t> sRows{NO_STOCK_ROW, NO_STOCK_ROW}; const int enKi = twoCover ? IDX_3 : 2;
                    if (twoCover) {
                        pawns.push_back(makePawn(ID_C2, {BAIT_X, BH - 1}, MP_ARTY, COST_ARTY, false, false, 0, 0));
                        ks.push_back(makeKnown({BAIT_X, BH - 1}, 0, MP_ARTY, ARTY_MIN_R, ARTY_MAX_R, true, false, false));
                        links.push_back({ID_C2, {BAIT_X, BH - 1}}); actors.push_back({2, ID_C2, {makePosCand(2, {BAIT_X, BH - 1}, {BAIT_X, BH - 1}, COST_ARTY)}}); sRows.push_back(NO_STOCK_ROW);
                    }
                    pawns.push_back(makePawn(ID_EN, {BEN_X, 2}, MP_HTANK, COST_HTANK, true, false, 0, 0));
                    ks.push_back(makeKnown({BEN_X, 2}, 1, MP_HTANK, 1, 1, true, true, false)); links.push_back({ID_EN, {BEN_X, 2}});
                    bLoc->units = std::move(pawns);
                    bLoc->weapon = [enKi](int a, int d, int dist) {
                        return (a == enKi && d == 0 && dist == 1) ? EN_VS_TANK : ((a != enKi && a != 0 && d == enKi && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R) ? ARTY_VS_EN : 0.0);
                    };
                    const auto bk = BattlefieldKnowledge::forTest(BW, BH, std::move(ks)); const auto bField = makeEmptyField(BW);
                    const auto bBuilt = buildProb(SESS_BAT, links, std::move(actors), sRows);
                    std::int64_t bWork = TEST_WORK; bLoc->workLeft = &bWork; const ReplyBoard bBoard = mkBoard(BW, BH, bLoc);
                    UnifiedTeamEvaluator bEv(*bBuilt.problem, bk, bField, props, *bLoc, bBoard, 1, bWork, neutralHqFn(), zeroSlotsFn());
                    std::vector<int> bCh(bBuilt.problem->actors().size(), 0); return bEv.evaluate(bCh).forwardCoverage;
                };
                expect(runBattery(true) > runBattery(false), "v5.11(b): cumulative multi-unit cover battery retaliation strictly exceeds single cover unit");
            }
        }

        void testPreFireRepairAndTurnPlanOrder(ExpectFn expect)
        {
            static constexpr int W = 10, H = 5, EN_X = 6, BS_HP_STEPS = 5, DMG_STEPS = 3;
            static constexpr double BS_HP = 5.0, BS_VS_SUB = 50.0, SUB_VS_BS = 55.0, ISO_DMG = 25.0;
            static constexpr MilliFunds REP_COST = 2'800'000, REAL_5 = 5'000'000, REAL_6 = 6'000'000;
            static constexpr qint32 ID_BOAT = 6401, ID_BS = 6402, ID_SUB = 6403; static constexpr std::uint64_t SESS = 6400;
            auto loc = std::make_shared<CombatTerrain>(); loc->width = W; loc->height = H; loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
            auto pBoat = makePawn(ID_BOAT, {1, 2}, MP_BOAT, COST_BOAT, false, false, 0, 0); pBoat.hasNativeWeapon = false; pBoat.supportsUnits = true;
            auto pBs = makePawn(ID_BS, {2, 2}, MP_ARTY, COST_BSHIP, false, false, 0, 0); pBs.realHp = BS_HP;
            loc->units = {pBoat, pBs, makePawn(ID_SUB, {EN_X, 2}, MP_ARTY, COST_SUB, true, false, 0, 0)};
            loc->weapon = [](int a, int d, int dist) {
                return (a == 1 && d == 2 && dist >= BSHIP_MIN_R && dist <= BSHIP_MAX_R) ? BS_VS_SUB : ((a == 2 && d == 1 && dist == 1) ? SUB_VS_BS : 0.0);
            };
            loc->ownFire = [](int a, TilePoint, int d, double hp, double, std::array<int, 2>) -> OwnFireReport {
                if (a == 1 && d == 2)
                    return {.damage = BS_VS_SUB * (static_cast<double>(ceilHpSteps(hp)) / static_cast<double>(UNIT_HP_STEPS)), .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                return {};
            };
            KnownUnit kBs = makeKnown({2, 2}, 0, MP_ARTY, BSHIP_MIN_R, BSHIP_MAX_R, true, true, false); kBs.hpRounded = BS_HP_STEPS;
            const auto k = BattlefieldKnowledge::forTest(W, H, {makeKnown({1, 2}, 0, MP_BOAT, 1, 1, false, true, false), kBs, makeKnown({EN_X, 2}, 1, MP_ARTY, 1, 1, true, true, false)});
            const std::vector<PropertyFacts> props; const auto field = makeEmptyField(W);
            auto setHp = [&](CandidateBundle & c) {
                c.actor.hpSteps = BS_HP_STEPS; auto rf = std::make_shared<ReplyFacts>(*c.replyFacts); rf->actorRealHp = BS_HP; c.replyFacts = std::move(rf);
            };
            CandidateBundle boatWait = makePosCand(0, {1, 2}, {1, 2}, COST_BOAT), boatRep = makePosCand(0, {1, 2}, {1, 2}, COST_BOAT);
            boatRep.bundle.components.push_back(serviceComponent({.partnerUnitId = 1, .serviceKind = ServiceActionKind::SupportSingle,
                .supportAction = SupportActionCode::SingleRepair, .partnerKnowledgeIndex = 1, .supportTargetTile = {2, 2}, .repairHealSteps = 1, .repairFundsCost = REP_COST}));
            CandidateBundle bsWait = makePosCand(1, {2, 2}, {2, 2}, COST_BSHIP), bsFire = makePosCand(1, {2, 2}, {2, 2}, COST_BSHIP);
            setHp(bsWait); setHp(bsFire);
            bsFire.bundle.components.push_back(fireComponent({.targetUnitId = 2, .targetTile = {EN_X, 2}, .targetReplacementCost = COST_SUB,
                .targetHpSteps = UNIT_HP_STEPS, .damageSteps = DMG_STEPS, .counterSteps = 0, .targetRealHp = static_cast<double>(UNIT_HP_STEPS),
                .isolated = {.damage = ISO_DMG, .counter = 0.0, .weapon = 0, .counterWeapon = -1}}));
            const auto built = buildProb(SESS, {{ID_BOAT, {1, 2}}, {ID_BS, {2, 2}}, {ID_SUB, {EN_X, 2}}},
                {{0, ID_BOAT, {boatWait, boatRep}}, {1, ID_BS, {bsWait, bsFire}}}, {NO_STOCK_ROW, NO_STOCK_ROW});
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            const std::array<int, 2> noRep{0, 1}, withRep{1, 1};
            const UnifiedTeamScore sNo = ev.evaluate(noRep), sRep = ev.evaluate(withRep);
            expect(sNo.valid && sRep.valid && sNo.realizedMaterial == REAL_5 && sRep.realizedMaterial == REAL_6 && sRep.worstEconomicValue > sNo.worstEconomicValue,
                   "v5.11(c): pre-fire SupportSingle repair evaluates repaired ally shot at +repairHealSteps HP");

            TurnPlan tp;
            const auto fireAct = tp.addAction({.unitId = ID_BS, .kind = PlanBundleKind::Fire, .actionId = QStringLiteral("ACTION_FIRE"),
                .path = {{2, 2}}, .destination = {2, 2}, .target = {EN_X, 2}, .targetUnitId = ID_SUB});
            const auto repAct = tp.addAction({.unitId = ID_BOAT, .kind = PlanBundleKind::Wait,
                .actionId = QStringLiteral("ACTION_SUPPORTSINGLE_REPAIR"), .path = {{1, 2}}, .destination = {1, 2}, .target = {2, 2}, .targetUnitId = ID_BS});
            const auto ord = tp.executionOrder();
            expect(ord.cycleMembers.empty() && ord.order.size() == 2 &&
                       std::ranges::find(ord.order, repAct) < std::ranges::find(ord.order, fireAct),
                   "v5.11(c): TurnPlan orders ACTION_SUPPORTSINGLE_REPAIR strictly before repaired ally ACTION_FIRE");
        }

        void testHqCapperKillDominanceAndCascade(ExpectFn expect)
        {
            // Sea-locked HQ capper kill strictly dominates wounding it to 2 HP.
            {
                static constexpr int W = 6, H = 3, WOUND_STEPS = 3;
                static constexpr double KILL_DMG = 100.0, WOUND_DMG = 30.0, EN_CTR = 5.0, CAP_HP = 5.0;
                static constexpr MilliFunds HQ_STRAT = 50'000'000; static constexpr qint32 ID_TANK = 6601, ID_CAP = 6602; static constexpr std::uint64_t SESS = 6600;
                auto loc = std::make_shared<CombatTerrain>(); loc->width = W; loc->height = H; loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                auto pCap = makePawn(ID_CAP, {2, 1}, MP_INF, COST_INF, true, false, 0, 0); pCap.capper = true; pCap.realHp = CAP_HP;
                loc->units = {makePawn(ID_TANK, {1, 1}, MP_TANK, COST_TANK, false, false, 0, 0), pCap};
                loc->weapon = [](int a, int d, int dist) { return dist != 1 ? 0.0 : (a == 0 && d == 1 ? KILL_DMG : (a == 1 && d == 0 ? EN_CTR : 0.0)); };
                loc->ownFire = [](int a, TilePoint from, int d, double, double, std::array<int, 2>) -> OwnFireReport {
                    return (a == 0 && d == 1) ? OwnFireReport{.damage = (from == TilePoint{1, 1} ? KILL_DMG : WOUND_DMG), .counter = 0.0, .weapon = 0, .counterWeapon = -1} : OwnFireReport{};
                };
                KnownUnit kCap = makeKnown({2, 1}, 1, MP_INF, 1, 1, true, true, false);
                kCap.hpRounded = CAP_HALF; kCap.canCapture = true; kCap.captureRate = CAP_HALF; kCap.capturePoints = CAP_HALF;
                const auto k = BattlefieldKnowledge::forTest(W, H, {makeKnown({1, 1}, 0, MP_TANK, 1, 1, true, true, false), kCap});
                PropertyFacts hq = makeProp(2, 1, 0, false, ObjectiveKind::Headquarters); hq.capturePoints = CAP_HALF; hq.capturerIndex = 1;
                const std::vector<PropertyFacts> props{hq}; const auto field = makeEmptyField(W);
                ProductionModelInput prodIn; prodIn.horizonTurns = HORIZON_STD; prodIn.width = W; prodIn.height = H; prodIn.nextTurnIncome = INC_CITY; prodIn.grids = loc->grids;
                prodIn.templates = {makeAvTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF, 1, 1, -1, true, true, {0.0})};
                prodIn.sites = {{.tile = {0, 0}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}}};
                prodIn.ownStrategicLoss[{2, 1}] = HQ_STRAT; UnifiedProductionModel prodModel(std::move(prodIn));
                CandidateBundle cWait = makePosCand(0, {1, 1}, {1, 1}, COST_TANK), cWound = makePosCand(0, {1, 1}, {2, 0}, COST_TANK), cKill = makePosCand(0, {1, 1}, {1, 1}, COST_TANK);
                cWound.bundle.path = {{1, 1}, {1, 0}, {2, 0}};
                cWound.bundle.components.push_back(fireComponent({.targetUnitId = 1, .targetTile = {2, 1}, .targetReplacementCost = COST_INF, .targetHpSteps = CAP_HALF,
                    .damageSteps = WOUND_STEPS, .counterSteps = 0, .targetRealHp = CAP_HP, .isolated = {.damage = WOUND_DMG, .counter = 0.0, .weapon = 0, .counterWeapon = -1}}));
                cKill.bundle.components.push_back(fireComponent({.targetUnitId = 1, .targetTile = {2, 1}, .targetReplacementCost = COST_INF, .targetHpSteps = CAP_HALF,
                    .damageSteps = CAP_HALF, .counterSteps = 0, .targetRealHp = CAP_HP, .isolated = {.damage = KILL_DMG, .counter = 0.0, .weapon = 0, .counterWeapon = -1}}));
                const auto built = buildProb(SESS, {{ID_TANK, {1, 1}}, {ID_CAP, {2, 1}}}, {{0, ID_TANK, {cWait, cWound, cKill}}}, {NO_STOCK_ROW});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn(), &prodModel);
                const std::array<int, 1> chWound{1}, chKill{2}; const UnifiedTeamScore sWound = ev.evaluate(chWound), sKill = ev.evaluate(chKill);
                expect(sKill.valid && sWound.valid && sKill.enemyDenial > sWound.enemyDenial && sKill.worstEconomicValue > sWound.worstEconomicValue,
                       "v5.11(d): killing 5-HP HQ capper strictly dominates wounding it to 2 HP");
            }
            // 3P HQ elimination cascade + Battleship bombardment unlocks guarded island in ferry continuation.
            {
                static constexpr int W = 10, H = 4, SEA_MAX = 5, ISL_X = 6, HQ_X = 8, BSHIP_X = 4;
                static constexpr double BSHIP_DMG = 95.0, ARTY_DMG = 45.0; static constexpr MilliFunds MIN_CASCADE_TR = 25'000'000;
                static constexpr qint32 ID_LDR = 6651, ID_CARGO = 6652, ID_BS = 6653, ID_EA = 6654, ID_EH = 6655; static constexpr std::uint64_t SESS = 6650;
                auto loc = std::make_shared<CombatTerrain>(); loc->width = W; loc->height = H;
                loc->grids = {makeGrid(W, H, [](int x, int) { return x >= ISL_X ? 1 : -1; }), makeGrid(W, H, [](int x, int) { return x <= ISL_X ? 1 : -1; })};
                auto pLdr = makePawn(ID_LDR, {2, 1}, MP_TANK, COST_LANDER, false, false, 1, 1);
                pLdr.hasNativeWeapon = false; pLdr.transportCapacity = true; pLdr.loadingPlace = 2; pLdr.loadedUnitCount = 1; pLdr.loadedCargoKis = {1}; pLdr.loadedCargoCost = COST_INF;
                auto pCargo = makePawn(ID_CARGO, {2, 1}, MP_INF, COST_INF, false, false, 0, 0); pCargo.present = false; pCargo.capper = true; pCargo.carrierKnowledgeIndex = 0; pCargo.cargoSlotIndex = 0;
                loc->units = {pLdr, pCargo, makePawn(ID_BS, {BSHIP_X, 0}, MP_ARTY, COST_BSHIP, false, false, 1, 1),
                              makePawn(ID_EA, {HQ_X, 1}, MP_ARTY, COST_ARTY, true, false, 0, 0), makePawn(ID_EH, {W - 1, H - 1}, MP_HTANK, COST_HTANK, true, false, 0, 0)};
                loc->weapon = [](int a, int d, int dist) {
                    return (a == 2 && (d == IDX_3 || d == IDX_4) && dist >= BSHIP_MIN_R && dist <= BSHIP_MAX_R) ? BSHIP_DMG
                        : ((a == IDX_3 && d == 1 && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R) ? ARTY_DMG : 0.0);
                };
                KnownUnit kCargo = makeKnown({2, 1}, 0, MP_INF, 1, 1, true, true, false); kCargo.canCapture = true; kCargo.captureRate = CAP_FULL; kCargo.carrier = 0;
                const auto k = BattlefieldKnowledge::forTest(W, H, {makeKnown({2, 1}, 0, MP_TANK, 1, 1, false, true, false), kCargo,
                    makeKnown({BSHIP_X, 0}, 0, MP_ARTY, BSHIP_MIN_R, BSHIP_MAX_R, true, false, false), makeKnown({HQ_X, 1}, 1, MP_ARTY, ARTY_MIN_R, ARTY_MAX_R, true, false, false),
                    makeKnown({W - 1, H - 1}, 1, MP_HTANK, 1, 1, true, true, false)}, 0, {Relation::Own, Relation::Enemy, Relation::Enemy});
                const std::vector<PropertyFacts> props{makeProp(HQ_X, 1, 1, false, ObjectiveKind::Headquarters), makeProp(W - 1, 0, 1), makeProp(W - 1, 2, 1)};
                const auto field = makeEmptyField(W);
                const auto built = buildProb(SESS, {{ID_LDR, {2, 1}}, {NO_UNIT, INVALID_TILE}, {ID_BS, {BSHIP_X, 0}}, {ID_EA, {HQ_X, 1}}, {ID_EH, {W - 1, H - 1}}},
                    {{0, ID_LDR, {makePosCand(0, {2, 1}, {SEA_MAX, 1}, COST_LANDER)}}, {2, ID_BS, {makePosCand(2, {BSHIP_X, 0}, {BSHIP_X, 0}, COST_BSHIP)}}}, {NO_STOCK_ROW, NO_STOCK_ROW});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                const std::array<int, 2> ch{0, 0}; const UnifiedTeamScore s = ev.evaluate(ch);
                expect(s.valid && s.transportValue >= MIN_CASCADE_TR, "v5.11(d): Battleship bombardment unlocks guarded 3P HQ elimination cascade for loaded Lander");
            }
        }

        void testBounceVacateAndCapturePreservation(ExpectFn expect)
        {
            // Bead Islands Day 5: capper captures island Factory instead of bouncing back into adjacent Lander.
            {
                static constexpr int W = 10, H = 3, ISL1_MAX = 3, ISL2_MIN = 7, FAR_FAC_X = 8, FAR_CITY_X = 9;
                static constexpr qint32 ID_INF = 6701, ID_LDR = 6702; static constexpr std::uint64_t SESS = 6700;
                auto loc = std::make_shared<CombatTerrain>(); loc->width = W; loc->height = H;
                loc->grids = {makeGrid(W, H, [](int x, int y) { return (y <= 1 && (x <= ISL1_MAX || x >= ISL2_MIN)) ? 1 : -1; }),
                              makeGrid(W, H, [](int x, int y) { return (y == 2 || x == 0 || (x >= ISL1_MAX + 1 && x <= ISL2_MIN)) ? 1 : -1; })};
                auto pInf = makePawn(ID_INF, {1, 0}, MP_INF, COST_INF, false, false, 0, 0); pInf.capper = true;
                auto pLdr = makePawn(ID_LDR, {0, 0}, MP_TANK, COST_LANDER, false, false, 1, 1);
                pLdr.hasNativeWeapon = false; pLdr.transportCapacity = true; pLdr.loadingPlace = 2; pLdr.unitType = GameEnums::UnitType_Naval; pLdr.compatiblePassengerKis = {0};
                loc->units = {pInf, pLdr};
                KnownUnit kInf = makeKnown({1, 0}, 0, MP_INF, 1, 1, true, true, false); kInf.canCapture = true; kInf.captureRate = CAP_FULL;
                const auto k = BattlefieldKnowledge::forTest(W, H, {kInf, makeKnown({0, 0}, 0, MP_TANK, 1, 1, false, true, false)});
                const std::vector<PropertyFacts> props{makeProp(ISL1_MAX, 0, NO_OWNER, true, ObjectiveKind::None, "INFANTRY"),
                    makeProp(2, 1, NO_OWNER, true, ObjectiveKind::None, "LANDER"), makeProp(FAR_FAC_X, 0, NO_OWNER, true, ObjectiveKind::None, "INFANTRY"), makeProp(FAR_CITY_X, 0, NO_OWNER)};
                const auto field = PropertyStockDiagnosticFixture::line({.width = W, .horizon = HORIZON_STD, .points = CAP_POINTS, .rate = CAP_FULL,
                    .movementPoints = MP_INF, .rowX = 1, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {{.x = ISL1_MAX, .income = INC_CITY, .owner = OwnerSign::Neutral}}});
                CandidateBundle infCap = makePosCand(0, {1, 0}, {ISL1_MAX, 0}, COST_INF), infLoad = makePosCand(0, {1, 0}, {0, 0}, COST_INF);
                infCap.bundle.path = {{1, 0}, {2, 0}, {ISL1_MAX, 0}};
                infCap.bundle.components.push_back(captureComponent({.income = {INC_CITY, INC_CITY}, .ownerBefore = OwnerSign::Neutral, .ownerAfter = OwnerSign::Ours, .turnsUntilOwned = 1}));
                ServiceFacts sf; sf.partnerUnitId = 1; sf.serviceKind = ServiceActionKind::Load; sf.partnerKnowledgeIndex = 1; sf.transportSlotsAvailable = 2;
                infLoad.bundle.components.push_back(serviceComponent(sf));
                const auto built = buildProb(SESS, {{ID_INF, {1, 0}}, {ID_LDR, {0, 0}}}, {{0, ID_INF, {infCap, infLoad}}, {1, ID_LDR, {makePosCand(1, {0, 0}, {0, 0}, COST_LANDER)}}}, {0, NO_STOCK_ROW});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                const std::array<int, 2> chCap{0, 0}, chBounce{1, 0}; const UnifiedTeamScore sCap = ev.evaluate(chCap), sBounce = ev.evaluate(chBounce);
                expect(sCap.valid && sBounce.valid && sCap.worstEconomicValue > sBounce.worstEconomicValue,
                       "v5.11(e): capper captures island Factory instead of bouncing back into adjacent Lander");
            }
            // Caustic Finale Day 10: firedInE0 attacker still forgoes small E0 shot to breach opened screen tile.
            {
                static constexpr int W = 7, H = 3, SCR_X = 2, EN_X = 4; static constexpr double BREACH_DMG = 95.0, SCRATCH_DMG = 10.0;
                static constexpr MilliFunds SCRATCH_CAP = 100'000; static constexpr qint32 ID_A = 6901, ID_S = 6902, ID_D = 6903, ID_E = 6904; static constexpr std::uint64_t SESS = 6900;
                auto loc = std::make_shared<CombatTerrain>(); loc->width = W; loc->height = H; loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                loc->units = {makePawn(ID_A, {1, 1}, MP_ARTY, COST_ARTY, false, false, 0, 0), makePawn(ID_S, {SCR_X, 1}, MP_INF, COST_INF, false, false, 0, 0),
                              makePawn(ID_D, {EN_X + 1, 1}, MP_INF, COST_INF, false, false, 0, 0), makePawn(ID_E, {EN_X, 1}, MP_TANK, COST_HTANK, true, false, 0, 0)};
                loc->weapon = [](int a, int d, int dist) { return dist != 1 ? 0.0 : (a == IDX_3 && d == 0 ? BREACH_DMG : (a == IDX_3 && d == 2 ? SCRATCH_DMG : 0.0)); };
                const auto k = BattlefieldKnowledge::forTest(W, H, {makeKnown({1, 1}, 0, MP_ARTY, ARTY_MIN_R, ARTY_MAX_R, true, false, false),
                    makeKnown({SCR_X, 1}, 0, MP_INF, 1, 1, true, true, false), makeKnown({EN_X + 1, 1}, 0, MP_INF, 1, 1, true, true, false), makeKnown({EN_X, 1}, 1, MP_TANK, 1, 1, true, true, false)});
                const std::vector<PropertyFacts> props; const auto field = makeEmptyField(W);
                const auto built = buildProb(SESS, {{ID_A, {1, 1}}, {ID_S, {SCR_X, 1}}, {ID_D, {EN_X + 1, 1}}, {ID_E, {EN_X, 1}}},
                    {{0, ID_A, {makePosCand(0, {1, 1}, {1, 1}, COST_ARTY)}}, {1, ID_S, {makePosCand(1, {SCR_X, 1}, {SCR_X, 1}, COST_INF)}},
                     {2, ID_D, {makePosCand(2, {EN_X + 1, 1}, {EN_X + 1, 1}, COST_INF)}}}, {NO_STOCK_ROW, NO_STOCK_ROW, NO_STOCK_ROW});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                ReplyPassEvaluation eval;
                eval.actors = {{.actorSlot = 0, .engineUnitId = ID_A, .candidateIndex = 0, .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = UNIT_HP_STEPS},
                               {.actorSlot = 1, .engineUnitId = ID_S, .candidateIndex = 0, .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = 0},
                               {.actorSlot = 2, .engineUnitId = ID_D, .candidateIndex = 0, .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = UNIT_HP_STEPS - 1}};
                eval.shots = {ReplyPassShot{.shooterIndex = IDX_3, .target = 2, .hpStepsBefore = UNIT_HP_STEPS, .hpStepsAfter = UNIT_HP_STEPS - 1, .counterCapital = 0,
                    .firingTile = {EN_X, 1}, .realBefore = static_cast<double>(UNIT_HP_STEPS), .realAfter = static_cast<double>(UNIT_HP_STEPS - 1), .targetCapital = SCRATCH_CAP, .targetKnowledge = 2}};
                expect(ev.testVacateRetaliationLoss(eval) > 0, "v5.11(f): VacateRetaliationLoss allows firedInE0 attacker to forgo small E0 shot to breach opened screen");
            }
            // Active partial capture must never be cancelled by in-place ACTION_WAIT during optimizeUnifiedTeam.
            {
                static constexpr int W = 6, H = 3; static constexpr qint32 ID_INF = 6951; static constexpr std::uint64_t SESS = 6950;
                auto loc = std::make_shared<CombatTerrain>(); loc->width = W; loc->height = H; loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                auto pInf = makePawn(ID_INF, {2, 0}, MP_INF, COST_INF, false, false, 0, 0); pInf.capper = true; loc->units = {pInf};
                KnownUnit kInf = makeKnown({2, 0}, 0, MP_INF, 1, 1, true, true, false); kInf.canCapture = true; kInf.captureRate = CAP_FULL; kInf.capturePoints = CAP_FULL;
                const auto k = BattlefieldKnowledge::forTest(W, H, {kInf});
                PropertyFacts city = makeProp(2, 0, NO_OWNER); city.capturerIndex = 0; city.capturePoints = CAP_FULL; city.captureRate = CAP_FULL; city.captureTurnsRemaining = 1;
                const std::vector<PropertyFacts> props{city};
                const auto field = PropertyStockDiagnosticFixture::line({.width = W, .horizon = HORIZON_STD, .points = CAP_POINTS, .rate = CAP_FULL,
                    .movementPoints = MP_INF, .rowX = 2, .carried = CAP_FULL, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {{.x = 2, .income = INC_CITY, .owner = OwnerSign::Neutral}}});
                CandidateBundle cWait = makePosCand(0, {2, 0}, {2, 0}, COST_INF), cCap = makePosCand(0, {2, 0}, {2, 0}, COST_INF);
                cCap.bundle.components.push_back(captureComponent({.income = {INC_CITY, INC_CITY}, .ownerBefore = OwnerSign::Neutral, .ownerAfter = OwnerSign::Ours, .turnsUntilOwned = 0}));
                const auto built = buildProb(SESS, {{ID_INF, {2, 0}}}, {{0, ID_INF, {cWait, cCap}}}, {0});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                const std::array<int, 1> start{0}, proposed{1};
                const auto res = optimizeUnifiedTeam(*built.problem, k, field, props, *loc, board, start, proposed, 1, work,
                    neutralHqFn(), zeroSlotsFn(), [](const std::vector<int> &) { return true; });
                expect(res.bestTeam.size() == 1 && res.bestTeam[0] == 1, "v5.11(g): optimizeUnifiedTeam preserves active partial capture instead of in-place ACTION_WAIT");
            }
        }

        void testForwardRendezvousAndStaging(ExpectFn expect)
        {
            static constexpr int W = 14, H = 14, MP_APC = 7, FAC1_X = 8, FAC2_X = 12, FAC_Y = 2;
            static constexpr int OWN_F1_X = 1, OWN_F1_Y = 10, OWN_F2_X = 3, OWN_F2_Y = 12, RDV_X = 1, RDV_Y = 7;
            static constexpr MilliFunds COST_APC = 5'000'000;
            // Mountain Ops Day 2: same-turn forward rendezvous (APC WAIT@(1,7) first -> INF LOAD@(1,7) second).
            {
                static constexpr qint32 ID_APC = 7021, ID_INF = 7022; static constexpr std::uint64_t SESS = 7020;
                auto loc = std::make_shared<CombatTerrain>(); loc->width = W; loc->height = H;
                loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                auto pApc = makePawn(ID_APC, {OWN_F2_X, OWN_F2_Y}, MP_APC, COST_APC, false, false, 0, 0);
                pApc.hasNativeWeapon = false; pApc.transportCapacity = true; pApc.loadingPlace = 1;
                pApc.compatiblePassengerKis = {1};
                auto pInf = makePawn(ID_INF, {OWN_F1_X, OWN_F1_Y}, MP_INF, COST_INF, false, false, 0, 0);
                pInf.capper = true;
                loc->units = {pApc, pInf};
                KnownUnit kApc = makeKnown({OWN_F2_X, OWN_F2_Y}, 0, MP_APC, 1, 1, false, true, false);
                KnownUnit kInf = makeKnown({OWN_F1_X, OWN_F1_Y}, 0, MP_INF, 1, 1, true, true, false);
                kInf.canCapture = true; kInf.captureRate = CAP_FULL;
                const auto k = BattlefieldKnowledge::forTest(W, H, {kApc, kInf});
                const std::vector<PropertyFacts> props{
                    makeProp(OWN_F1_X, OWN_F1_Y, 0, true, ObjectiveKind::None, "INFANTRY"),
                    makeProp(OWN_F2_X, OWN_F2_Y, 0, true, ObjectiveKind::None, "INFANTRY"),
                    makeProp(FAC1_X, FAC_Y, NO_OWNER, true, ObjectiveKind::None, "INFANTRY"),
                    makeProp(FAC2_X, FAC_Y, NO_OWNER, true, ObjectiveKind::None, "INFANTRY"),
                };
                const auto field = makeEmptyField(W);
                CandidateBundle apcStay = makePosCand(0, {OWN_F2_X, OWN_F2_Y}, {OWN_F2_X, OWN_F2_Y}, COST_APC);
                CandidateBundle apcBack = makePosCand(0, {OWN_F2_X, OWN_F2_Y}, {0, OWN_F1_Y}, COST_APC);
                CandidateBundle apcRdv = makePosCand(0, {OWN_F2_X, OWN_F2_Y}, {RDV_X, RDV_Y}, COST_APC);
                CandidateBundle infStay = makePosCand(1, {OWN_F1_X, OWN_F1_Y}, {OWN_F1_X, OWN_F1_Y}, COST_INF);
                CandidateBundle infSide = makePosCand(1, {OWN_F1_X, OWN_F1_Y}, {2, OWN_F1_Y}, COST_INF);
                CandidateBundle infWalk = makePosCand(1, {OWN_F1_X, OWN_F1_Y}, {RDV_X, RDV_Y}, COST_INF);
                CandidateBundle infLoadRdv = makePosCand(1, {OWN_F1_X, OWN_F1_Y}, {RDV_X, RDV_Y}, COST_INF);
                ServiceFacts sf; sf.partnerUnitId = 0; sf.serviceKind = ServiceActionKind::Load;
                sf.partnerKnowledgeIndex = 0; sf.transportSlotsAvailable = 1;
                infLoadRdv.bundle.components.push_back(serviceComponent(sf));
                const auto built = buildProb(SESS, {{ID_APC, {OWN_F2_X, OWN_F2_Y}}, {ID_INF, {OWN_F1_X, OWN_F1_Y}}},
                    {{0, ID_APC, {apcStay, apcBack, apcRdv}}, {1, ID_INF, {infStay, infSide, infWalk, infLoadRdv}}},
                    {NO_STOCK_ROW, NO_STOCK_ROW});
                const std::array<int, 2> orphanTeam{1, IDX_3};
                const auto orphanReplay = replayMasterAssignment(*built.problem, orphanTeam);
                expect(orphanReplay.error == MasterAssignmentReplayError::DependencyRejected,
                       "v5.11(h): replay rejects forward-rendezvous ACTION_LOAD when transport does not wait at q");
                const std::array<int, 2> rdvTeam{2, IDX_3};
                const auto rdvReplay = replayMasterAssignment(*built.problem, rdvTeam);
                int apcPos = -1, infPos = -1;
                for (int i = 0; i < static_cast<int>(rdvReplay.ordering.order.size()); ++i)
                {
                    const auto uid = rdvReplay.plan.action(rdvReplay.ordering.order[static_cast<std::size_t>(i)]).unitId;
                    if (uid == ID_APC) apcPos = i;
                    if (uid == ID_INF) infPos = i;
                }
                expect(rdvReplay.error == MasterAssignmentReplayError::None && apcPos >= 0 && infPos > apcPos,
                       "v5.11(h): replay accepts forward-rendezvous LOAD and orders transport WAIT before passenger LOAD");
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                const std::array<int, 2> start{1, 1}, proposed{1, 1};
                const auto res = optimizeUnifiedTeam(*built.problem, k, field, props, *loc, board, start, proposed, 1, work,
                    neutralHqFn(), zeroSlotsFn(), [](const std::vector<int> &) { return true; });
                expect(res.bestTeam.size() == 2 && res.bestTeam[0] == 2 && res.bestTeam[1] == IDX_3,
                       "v5.11(h): optimizeUnifiedTeam selects same-turn forward rendezvous APC->(1,7) + INF LOAD@(1,7)");
            }
            // Mountain Ops empty APC stages 3 MP forward of open factory (1,10) at (1,7) instead of retreating to (0,10).
            {
                static constexpr qint32 ID_APC = 7031, ID_FAR_INF = 7032; static constexpr std::uint64_t SESS = 7030;
                auto loc = std::make_shared<CombatTerrain>(); loc->width = W; loc->height = H;
                loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                auto pApc = makePawn(ID_APC, {OWN_F2_X, OWN_F2_Y}, MP_APC, COST_APC, false, false, 0, 0);
                pApc.hasNativeWeapon = false; pApc.transportCapacity = true; pApc.loadingPlace = 1;
                pApc.compatiblePassengerKis = {1};
                auto pFarInf = makePawn(ID_FAR_INF, {W - 1, H - 1}, MP_INF, COST_INF, false, false, 0, 0);
                pFarInf.capper = true;
                loc->units = {pApc, pFarInf};
                KnownUnit kFarInf = makeKnown({W - 1, H - 1}, 0, MP_INF, 1, 1, true, true, false);
                kFarInf.canCapture = true; kFarInf.captureRate = CAP_FULL; kFarInf.hasMoved = true;
                const auto k = BattlefieldKnowledge::forTest(
                    W, H, {makeKnown({OWN_F2_X, OWN_F2_Y}, 0, MP_APC, 1, 1, false, true, false), kFarInf});
                const std::vector<PropertyFacts> props{
                    makeProp(OWN_F1_X, OWN_F1_Y, 0, true, ObjectiveKind::None, "INFANTRY"),
                    makeProp(OWN_F2_X, OWN_F2_Y, 0, true, ObjectiveKind::None, "INFANTRY"),
                    makeProp(FAC1_X, FAC_Y, NO_OWNER, true, ObjectiveKind::None, "INFANTRY"),
                    makeProp(FAC2_X, FAC_Y, NO_OWNER, true, ObjectiveKind::None, "INFANTRY"),
                };
                const auto field = makeEmptyField(W);
                CandidateBundle apcStay = makePosCand(0, {OWN_F2_X, OWN_F2_Y}, {OWN_F2_X, OWN_F2_Y}, COST_APC);
                CandidateBundle apcBack = makePosCand(0, {OWN_F2_X, OWN_F2_Y}, {0, OWN_F1_Y}, COST_APC);
                CandidateBundle apcStage = makePosCand(0, {OWN_F2_X, OWN_F2_Y}, {RDV_X, RDV_Y}, COST_APC);
                const auto built = buildProb(SESS, {{ID_APC, {OWN_F2_X, OWN_F2_Y}}, {ID_FAR_INF, {W - 1, H - 1}}},
                    {{0, ID_APC, {apcStay, apcBack, apcStage}}}, {NO_STOCK_ROW});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                const std::array<int, 1> start{1}, proposed{1};
                const auto res = optimizeUnifiedTeam(*built.problem, k, field, props, *loc, board, start, proposed, 1, work,
                    neutralHqFn(), zeroSlotsFn(), [](const std::vector<int> &) { return true; });
                expect(res.bestTeam.size() == 1 && res.bestTeam[0] == 2,
                       "v5.11(i): empty APC stages 3 MP forward of open factory at (1,7) over retreating to (0,10)");
            }
        }

        void testLateGameProductionPerfAndHorizonClamp(ExpectFn expect)
        {
            static constexpr int MAP_W = 24, MAP_H = 20, OWN_SITES = 6, EXACT_SUB = 4, ENEMY_CNT = 12, PROP_CNT = 25;
            static constexpr int PROP_GRID_COLS = 5, PROP_STEP = 4, ENEMY_ROW_SPAN = 4, ENEMY_COL_SPAN = 6, ENEMY_X0 = 14;
            static constexpr int SITE_Y_BASE = 2, SITE_Y_STEP = 3, ENEMY_SITE_X = 22, ENEMY_SITE_Y_BASE = 3, ENEMY_SITE_Y_STEP = 4;
            static constexpr int THREADS_4 = 4, MAX_H0_MS = 20;
#ifdef NDEBUG
            static constexpr std::int64_t MAX_BUDGET_MS = 200;
#else
            static constexpr std::int64_t MAX_BUDGET_MS = 2000;
#endif
            static constexpr int MP_MECH = 2, MP_RECON = 8, MP_MEGA = 4, AMMO_9 = 9, AMMO_8 = 8, AMMO_3 = 3;
            static constexpr MilliFunds FUNDS_25K = 25'000'000, INC_20K = 20'000'000, ENEMY_FUNDS_20K = 20'000'000;
            static constexpr MilliFunds COST_MECH = 3'000'000, COST_RECON = 4'000'000, COST_FLAK = 8'000'000;
            static constexpr MilliFunds COST_NEO = 22'000'000, COST_MEGA = 28'000'000, DIRECT_CAP_35K = 35'000'000;
            static constexpr MilliFunds ENEMY_CAP_50K = 50'000'000;
            static constexpr double DMG_TANK_V_TANK = 55.0, DMG_ARTY_V_TANK = 70.0, DMG_MD_V_TANK = 85.0;
            static constexpr double DMG_NEO_V_TANK = 105.0, DMG_MEGA_V_TANK = 180.0, DMG_INF_V_TANK = 5.0;
            static constexpr double DMG_MECH_V_TANK = 55.0, DMG_RECON_V_TANK = 6.0, DMG_FLAK_V_TANK = 25.0;

            MobilityCostGrid grid = makeGrid(MAP_W, MAP_H, [](int, int) { return 1; });
            auto mkTmpl = [&](const char * id, MilliFunds cost, int mp, int minR, int maxR, int ammo,
                              bool mvFire, bool cap, double dmgVsTank) {
                ProductionUnitTemplate t;
                t.unitId = QString::fromLatin1(id);
                t.cost = cost; t.movementPoints = mp; t.minRange = minR; t.maxRange = maxR; t.maxAmmo = ammo;
                t.canMoveAndFire = mvFire; t.canCapture = cap; t.captureRate = cap ? CAP_FULL : 0;
                t.hasWeapons = true; t.gridId = 0;
                t.baseDamageVsEnemy.assign(static_cast<std::size_t>(ENEMY_CNT), dmgVsTank);
                t.enemyFirstStrikeVsMe.assign(static_cast<std::size_t>(ENEMY_CNT), DMG_TANK_V_TANK);
                t.returnDamageFromEnemy.assign(static_cast<std::size_t>(ENEMY_CNT), mvFire ? DMG_TANK_V_TANK : 0.0);
                t.counterDamageWhenStruck.assign(static_cast<std::size_t>(ENEMY_CNT), mvFire ? dmgVsTank : 0.0);
                t.baseDamageVsTemplate.assign(AMMO_9, dmgVsTank);
                return t;
            };
            ProductionModelInput inp;
            inp.width = MAP_W; inp.height = MAP_H; inp.horizonTurns = HORIZON_STD;
            inp.currentFunds = FUNDS_25K; inp.nextTurnIncome = INC_20K;
            inp.friendlyDirectCapital = DIRECT_CAP_35K; inp.totalFriendlyCombatCapital = DIRECT_CAP_35K;
            inp.friendlyCombatUnitCount = OWN_SITES; inp.friendlyScreenBodies = ENEMY_CNT;
            inp.enemyDirectCapital = ENEMY_CAP_50K; inp.totalEnemyCombatCapital = ENEMY_CAP_50K;
            inp.enemyDirectCount = ENEMY_CNT;
            inp.grids.push_back(grid);
            inp.templates = {
                mkTmpl("INFANTRY", COST_INF, MP_INF, 1, 1, 0, true, true, DMG_INF_V_TANK),
                mkTmpl("MECH", COST_MECH, MP_MECH, 1, 1, AMMO_3, true, true, DMG_MECH_V_TANK),
                mkTmpl("RECON", COST_RECON, MP_RECON, 1, 1, 0, true, false, DMG_RECON_V_TANK),
                mkTmpl("ARTILLERY", COST_ARTY, MP_ARTY, ARTY_MIN_R, ARTY_MAX_R, AMMO_9, false, false, DMG_ARTY_V_TANK),
                mkTmpl("LIGHT_TANK", COST_TANK, MP_TANK, 1, 1, AMMO_9, true, false, DMG_TANK_V_TANK),
                mkTmpl("FLAK", COST_FLAK, MP_TANK, 1, 1, AMMO_9, true, false, DMG_FLAK_V_TANK),
                mkTmpl("MD_TANK", COST_HTANK, MP_HTANK, 1, 1, AMMO_8, true, false, DMG_MD_V_TANK),
                mkTmpl("NEOTANK", COST_NEO, MP_TANK, 1, 1, AMMO_8, true, false, DMG_NEO_V_TANK),
                mkTmpl("MEGATANK", COST_MEGA, MP_MEGA, 1, 1, AMMO_3, true, false, DMG_MEGA_V_TANK),
            };
            std::vector<int> allTi;
            for (int i = 0; i < static_cast<int>(inp.templates.size()); ++i)
                allTi.push_back(i);
            std::vector<TilePoint> ownTiles;
            for (int s = 0; s < OWN_SITES; ++s)
            {
                const TilePoint tp{1, SITE_Y_BASE + s * SITE_Y_STEP};
                ownTiles.push_back(tp);
                inp.sites.push_back(UnifiedProductionSite{
                    .tile = tp, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"),
                    .buildableTemplateIndices = allTi});
            }
            for (int s = 0; s < EXACT_SUB; ++s)
            {
                inp.sites.push_back(UnifiedProductionSite{
                    .tile = {ENEMY_SITE_X, ENEMY_SITE_Y_BASE + s * ENEMY_SITE_Y_STEP},
                    .owner = OwnerSign::Enemy, .buildingId = QStringLiteral("FACTORY"),
                    .buildableTemplateIndices = allTi, .ownerAvailableFunds = ENEMY_FUNDS_20K});
            }
            for (int e = 0; e < ENEMY_CNT; ++e)
            {
                inp.enemies.push_back(ProductionEnemyUnit{
                    .tile = {ENEMY_X0 + (e % ENEMY_COL_SPAN), SITE_Y_BASE + (e / ENEMY_COL_SPAN) * ENEMY_ROW_SPAN},
                    .gridId = 0, .replacementCost = COST_TANK, .hp = static_cast<double>(CAP_FULL),
                    .movementPoints = MP_TANK, .canMoveAndFire = true});
            }
            for (int p = 0; p < PROP_CNT; ++p)
            {
                inp.properties.push_back(ProductionCapturableProperty{
                    .tile = {PROP_STEP + (p % PROP_GRID_COLS) * PROP_STEP, 1 + (p / PROP_GRID_COLS) * PROP_STEP},
                    .income = INC_CITY, .owner = OwnerSign::Neutral, .claimedTurn = HORIZON_STD});
            }
            const std::vector<TilePoint> exactTiles(ownTiles.begin(), ownTiles.begin() + EXACT_SUB);
            const auto runWithThreads = [&](int threads, std::int64_t & bigMs, std::int64_t & exactMs,
                                            ProductionPlan & bigOut, ProductionPlan & exactOut) {
                const QByteArray prevEnv = qgetenv("COW_UNIFIED_THREADS");
                qputenv("COW_UNIFIED_THREADS", QByteArray::number(threads));
                UnifiedProductionModel mdl(inp);
                const auto t0 = std::chrono::steady_clock::now();
                bigOut = mdl.planBuilds(ownTiles, FUNDS_25K);
                const auto t1 = std::chrono::steady_clock::now();
                exactOut = mdl.planBuilds(exactTiles, FUNDS_25K);
                const auto t2 = std::chrono::steady_clock::now();
                bigMs = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
                exactMs = std::chrono::duration_cast<std::chrono::milliseconds>(t2 - t1).count();
                if (prevEnv.isEmpty())
                    qunsetenv("COW_UNIFIED_THREADS");
                else
                    qputenv("COW_UNIFIED_THREADS", prevEnv);
            };
            std::int64_t big1Ms = 0, exact1Ms = 0, big4Ms = 0, exact4Ms = 0;
            ProductionPlan big1, exact1, big4, exact4;
            runWithThreads(1, big1Ms, exact1Ms, big1, exact1);
            runWithThreads(THREADS_4, big4Ms, exact4Ms, big4, exact4);
            expect(big1Ms < MAX_BUDGET_MS && exact1Ms < MAX_BUDGET_MS && big4Ms < MAX_BUDGET_MS && exact4Ms < MAX_BUDGET_MS,
                   "v5.11(j): 6-factory $25k H=10 big and 4-site exact planBuilds stay under budget without carryover blowup");
            expect(big1.totalValue == big4.totalValue && big1.todayUtility == big4.todayUtility &&
                       big1.spentFunds == big4.spentFunds && big1.orders.size() == big4.orders.size() &&
                       exact1.totalValue == exact4.totalValue && exact1.todayUtility == exact4.todayUtility &&
                       exact1.spentFunds == exact4.spentFunds && exact1.orders.size() == exact4.orders.size(),
                   "v5.11(j): 6-factory $25k H=10 planBuilds is bit-identical across 1T and 4T");

            // Lock-free concurrent worker marginalOpenSitesValue across distinct site subsets must match 1T bit-identically.
            {
                UnifiedProductionModel sharedMdl(inp);
                std::vector<std::vector<TilePoint>> subsets{
                    ownTiles, exactTiles,
                    {ownTiles[0], ownTiles[1], ownTiles[2]},
                    {ownTiles[1], ownTiles[2], ownTiles[3], ownTiles[4]}};
                std::vector<MilliFunds> seqVals(subsets.size(), 0);
                for (std::size_t i = 0; i < subsets.size(); ++i)
                    seqVals[i] = sharedMdl.marginalOpenSitesValue(subsets[i], FUNDS_25K);
                UnifiedProductionModel parMdl(inp);
                std::vector<MilliFunds> parVals(subsets.size(), 0);
                UnifiedThreadPool::instance().parallelFor(
                    static_cast<int>(subsets.size()), THREADS_4,
                    [&](int, int idx) {
                        parVals[static_cast<std::size_t>(idx)] =
                            parMdl.marginalOpenSitesValue(subsets[static_cast<std::size_t>(idx)], FUNDS_25K);
                    });
                expect(parVals == seqVals,
                       "v5.11(j): lock-free parallel worker marginalOpenSitesValue matches 1T bit-identically");
            }

            // Final-turn horizon=0 and horizon=1 return immediately with zero orders and zero crash.
            for (const int hClamp : {0, 1})
            {
                ProductionModelInput hInp = inp;
                hInp.horizonTurns = hClamp;
                const auto t0 = std::chrono::steady_clock::now();
                UnifiedProductionModel hMdl(hInp);
                const ProductionPlan hPlan = hMdl.planBuilds(ownTiles, FUNDS_25K);
                const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                expect(hPlan.orders.empty() && hPlan.totalValue == 0 && elapsedMs < MAX_H0_MS,
                       "v5.11(j): horizon<=1 final-turn production plan returns empty immediately");
            }
        }

        void testMultiGridWallCompPointerStability(ExpectFn expect)
        {
            // Nested ensureWallCompForGrid calls across distinct enemy grids inside pullback cover must not invalidate wallCompPtr.
            static constexpr int W = 12, H = 7, GRID_CNT = 4, ROW_MID = 3, ARTY_X = 2, TGT_X = 5, EN_X = 8;
            static constexpr int EN_Y0 = 3, EN_Y1 = 1, EN_Y2 = 5, EN_Y3 = 2, GRID_2 = 2, GRID_3 = 3;
            static constexpr qint32 ID_ARTY = 7401, ID_TGT = 7402, ID_E0 = 7403, ID_E1 = 7404, ID_E2 = 7405, ID_E3 = 7406;
            static constexpr std::uint64_t SESS = 7400;
            static constexpr double DMG_HIGH = 75.0, DMG_MED = 55.0;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W;
            loc->height = H;
            for (int g = 0; g < GRID_CNT; ++g)
                loc->grids.push_back(makeGrid(W, H, [](int, int) { return 1; }));
            auto pArty = makePawn(ID_ARTY, {ARTY_X, ROW_MID}, MP_ARTY, COST_ARTY, false, false, 0, 0);
            auto pTgt = makePawn(ID_TGT, {TGT_X, ROW_MID}, MP_TANK, COST_TANK, false, false, 0, 0);
            auto pE0 = makePawn(ID_E0, {EN_X, EN_Y0}, MP_TANK, COST_TANK, true, false, 0, 0);
            auto pE1 = makePawn(ID_E1, {EN_X, EN_Y1}, MP_TANK, COST_TANK, true, false, 1, 1);
            auto pE2 = makePawn(ID_E2, {EN_X, EN_Y2}, MP_TANK, COST_TANK, true, false, GRID_2, GRID_2);
            auto pE3 = makePawn(ID_E3, {EN_X + 1, EN_Y3}, MP_TANK, COST_TANK, true, false, GRID_3, GRID_3);
            loc->units = {pArty, pTgt, pE0, pE1, pE2, pE3};
            loc->weapon = [](int att, int def, int dist) -> double {
                if (att == 0 && def >= 2 && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R)
                    return DMG_HIGH;
                if (att >= 2 && def == 1 && dist == 1)
                    return DMG_MED;
                if (att == 1 && def >= 2 && dist == 1)
                    return DMG_MED;
                return 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W, H, {
                makeKnown({ARTY_X, ROW_MID}, 0, MP_ARTY, ARTY_MIN_R, ARTY_MAX_R, true, false, false),
                makeKnown({TGT_X, ROW_MID}, 0, MP_TANK, 1, 1, true, true, false),
                makeKnown({EN_X, EN_Y0}, 1, MP_TANK, 1, 1, true, true, false),
                makeKnown({EN_X, EN_Y1}, 1, MP_TANK, 1, 1, true, true, false),
                makeKnown({EN_X, EN_Y2}, 1, MP_TANK, 1, 1, true, true, false),
                makeKnown({EN_X + 1, EN_Y3}, 1, MP_TANK, 1, 1, true, true, false)});
            const std::vector<PropertyFacts> props;
            const auto field = makeEmptyField(W);
            const auto built = buildProb(SESS,
                {{ID_ARTY, {ARTY_X, ROW_MID}}, {ID_TGT, {TGT_X, ROW_MID}},
                 {ID_E0, {EN_X, EN_Y0}}, {ID_E1, {EN_X, EN_Y1}}, {ID_E2, {EN_X, EN_Y2}}, {ID_E3, {EN_X + 1, EN_Y3}}},
                {{0, ID_ARTY, {makePosCand(0, {ARTY_X, ROW_MID}, {ARTY_X, ROW_MID}, COST_ARTY)}},
                 {1, ID_TGT, {makePosCand(1, {TGT_X, ROW_MID}, {TGT_X, ROW_MID}, COST_TANK),
                              makePosCand(1, {TGT_X, ROW_MID}, {TGT_X - 1, ROW_MID}, COST_TANK)}}},
                {NO_STOCK_ROW, NO_STOCK_ROW});
            std::int64_t work = TEST_WORK;
            loc->workLeft = &work;
            const ReplyBoard board = mkBoard(W, H, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            const std::array<int, 2> teamHold{0, 0};
            const std::array<int, 2> teamPull{0, 1};
            const UnifiedTeamScore sHold = ev.evaluate(teamHold);
            const UnifiedTeamScore sPull = ev.evaluate(teamPull);
            expect(sHold.valid && sPull.valid,
                   "v5.11(k): multi-grid nested ensureWallCompForGrid pullback cover stays pointer-stable");
        }

        void testMidTurnHasMovedInvariance(ExpectFn expect)
        {
            // Caustic Finale Day 3: already-moved Infantry capturing Factory (10/20 CP) keeps next Infantry on its own City capture, and 0-actor evaluate stays valid.
            {
                static constexpr int W = 8, H = 3, CITY_X = 1, INF2_X = 2, SWERVE_X = 4, FAC_X = 6;
                static constexpr MilliFunds NEXT_INC = 7'000'000;
                static constexpr double TANK_VS_INF = 75.0;
                static constexpr qint32 ID_INF_MOVED = 7401, ID_INF_NEXT = 7402;
                static constexpr std::uint64_t SESS_ONE = 7400, SESS_ZERO = 7405;
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W; loc->height = H;
                loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                auto pMoved = makePawn(ID_INF_MOVED, {FAC_X, 0}, MP_INF, COST_INF, false, false, 0, 0);
                pMoved.capper = true;
                auto pNext = makePawn(ID_INF_NEXT, {INF2_X, 0}, MP_INF, COST_INF, false, false, 0, 0);
                pNext.capper = true;
                loc->units = {pMoved, pNext};
                KnownUnit kMoved = makeKnown({FAC_X, 0}, 0, MP_INF, 1, 1, true, true, false);
                kMoved.hasMoved = true; kMoved.canCapture = true; kMoved.captureRate = CAP_FULL; kMoved.capturePoints = CAP_FULL;
                KnownUnit kNext = makeKnown({INF2_X, 0}, 0, MP_INF, 1, 1, true, true, false);
                kNext.canCapture = true; kNext.captureRate = CAP_FULL;
                const auto k = BattlefieldKnowledge::forTest(W, H, {kMoved, kNext});
                PropertyFacts fac = makeProp(FAC_X, 0, NO_OWNER, true, ObjectiveKind::None, "LIGHT_TANK");
                fac.capturerIndex = 0; fac.capturePoints = CAP_FULL; fac.captureRate = CAP_FULL; fac.captureTurnsRemaining = 1;
                PropertyFacts city = makeProp(CITY_X, 0, NO_OWNER);
                const std::vector<PropertyFacts> props{fac, city};
                const auto field = PropertyStockDiagnosticFixture::line({
                    .width = W, .horizon = HORIZON_STD, .points = CAP_POINTS, .rate = CAP_FULL,
                    .movementPoints = MP_INF, .rowX = INF2_X, .carried = 0,
                    .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                    .columns = {{.x = CITY_X, .income = INC_CITY, .owner = OwnerSign::Neutral},
                                {.x = FAC_X, .income = INC_CITY, .owner = OwnerSign::Neutral}}});
                ProductionModelInput prodIn;
                prodIn.horizonTurns = HORIZON_STD; prodIn.width = W; prodIn.height = H;
                prodIn.nextTurnIncome = NEXT_INC; prodIn.grids = loc->grids;
                prodIn.templates = {makeAvTmpl(QStringLiteral("LIGHT_TANK"), COST_TANK, MP_TANK, 1, 1, -1, true, false, {TANK_VS_INF})};
                prodIn.enemies = {{.tile = {W - 1, H - 1}, .gridId = 0, .replacementCost = COST_INF,
                    .hp = static_cast<double>(UNIT_HP_STEPS), .movementPoints = MP_INF,
                    .minRange = 1, .maxRange = 1, .canMoveAndFire = true}};
                prodIn.sites = {{.tile = {FAC_X, 0}, .owner = OwnerSign::Neutral, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}}};
                UnifiedProductionModel prodModel(std::move(prodIn));

                CandidateBundle cCapCity = makePosCand(1, {INF2_X, 0}, {CITY_X, 0}, COST_INF);
                cCapCity.bundle.path = {{INF2_X, 0}, {CITY_X, 0}};
                cCapCity.bundle.components.push_back(captureComponent({
                    .income = {INC_CITY, INC_CITY}, .ownerBefore = OwnerSign::Neutral, .ownerAfter = OwnerSign::Ours, .turnsUntilOwned = 1}));
                CandidateBundle cSwerveFac = makePosCand(1, {INF2_X, 0}, {SWERVE_X, 0}, COST_INF);
                cSwerveFac.bundle.path = {{INF2_X, 0}, {INF2_X + 1, 0}, {SWERVE_X, 0}};
                const auto built = buildProb(SESS_ONE, {{ID_INF_MOVED, {FAC_X, 0}}, {ID_INF_NEXT, {INF2_X, 0}}},
                    {{1, ID_INF_NEXT, {cCapCity, cSwerveFac}}}, {0});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn(), &prodModel);
                const std::array<int, 1> chCity{0}, chSwerve{1};
                const UnifiedTeamScore sCity = ev.evaluate(chCity), sSwerve = ev.evaluate(chSwerve);
                expect(sCity.valid && sSwerve.valid && sCity.postReplyStock > sSwerve.postReplyStock &&
                           sCity.worstEconomicValue > sSwerve.worstEconomicValue,
                       "v5.11(l): mid-turn hasMoved capper on Factory preserves Turn-1 ownership so next capper captures its own City");

                const auto zeroBuilt = buildProb(SESS_ZERO, {{ID_INF_MOVED, {FAC_X, 0}}, {ID_INF_NEXT, {INF2_X, 0}}}, {}, {});
                std::int64_t zWork = TEST_WORK; loc->workLeft = &zWork;
                UnifiedTeamEvaluator zEv(*zeroBuilt.problem, k, field, props, *loc, board, 1, zWork, neutralHqFn(), zeroSlotsFn(), &prodModel);
                const UnifiedTeamScore zScore = zEv.evaluate(std::span<const int>{});
                expect(zScore.valid && zScore.postReplyStock > 0 && zScore.worstEconomicValue > 0,
                       "v5.11(l): 0-actor UnifiedTeamEvaluator scores end-of-turn hasMoved board state cleanly");
            }
            // Kanbei Arrives! mid-turn F1 cover invariance: already-moved Heavy Tank still deters E0 striker on remaining capper.
            {
                static constexpr int W = 7, H = 3, CAP_X = 2, COVER_X = 1, EN_X = 4;
                static constexpr double HT_VS_TANK = 105.0, TANK_VS_INF = 75.0, INF_CTR = 5.0;
                static constexpr MilliFunds HIT_STAKE = 700'000;
                static constexpr qint32 ID_CAP = 7411, ID_HT = 7412, ID_ET = 7413;
                static constexpr std::uint64_t SESS = 7410;
                auto loc = std::make_shared<CombatTerrain>(); loc->width = W; loc->height = H;
                loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                auto pCap = makePawn(ID_CAP, {CAP_X, 1}, MP_INF, COST_INF, false, false, 0, 0); pCap.capper = true;
                auto pHt = makePawn(ID_HT, {COVER_X, 1}, MP_HTANK, COST_HTANK, false, false, 0, 0);
                auto pEt = makePawn(ID_ET, {EN_X, 1}, MP_TANK, COST_TANK, true, false, 0, 0);
                loc->units = {pCap, pHt, pEt};
                loc->weapon = [](int a, int d, int dist) {
                    if (dist != 1) return 0.0;
                    if (a == 1 && d == 2) return HT_VS_TANK;
                    if (a == 2 && d == 0) return TANK_VS_INF;
                    if (a == 0 && d == 2) return INF_CTR;
                    return 0.0;
                };
                KnownUnit kCap = makeKnown({CAP_X, 1}, 0, MP_INF, 1, 1, true, true, false);
                kCap.canCapture = true; kCap.captureRate = CAP_FULL;
                KnownUnit kHt = makeKnown({COVER_X, 1}, 0, MP_HTANK, 1, 1, true, true, false);
                kHt.hasMoved = true;
                const auto k = BattlefieldKnowledge::forTest(W, H, {kCap, kHt, makeKnown({EN_X, 1}, 1, MP_TANK, 1, 1, true, true, false)});
                const std::vector<PropertyFacts> props{makeProp(CAP_X, 1, NO_OWNER)};
                const auto field = makeEmptyField(W);
                CandidateBundle cCap = makePosCand(0, {CAP_X, 1}, {CAP_X, 1}, COST_INF);
                cCap.bundle.components.push_back(captureComponent({
                    .income = {INC_CITY, INC_CITY}, .ownerBefore = OwnerSign::Neutral, .ownerAfter = OwnerSign::Ours, .turnsUntilOwned = 1}));
                const auto built = buildProb(SESS, {{ID_CAP, {CAP_X, 1}}, {ID_HT, {COVER_X, 1}}, {ID_ET, {EN_X, 1}}},
                    {{0, ID_CAP, {cCap}}}, {NO_STOCK_ROW});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                ReplyPassEvaluation eval;
                eval.actors = {{.actorSlot = 0, .engineUnitId = ID_CAP, .candidateIndex = 0, .dayStartSteps = UNIT_HP_STEPS,
                    .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = IDX_3}};
                eval.shots = {ReplyPassShot{.shooterIndex = 2, .target = 0, .hpStepsBefore = UNIT_HP_STEPS, .hpStepsAfter = IDX_3,
                    .counterCapital = 0, .firingTile = {CAP_X + 1, 1}, .realBefore = static_cast<double>(UNIT_HP_STEPS),
                    .realAfter = static_cast<double>(IDX_3), .targetCapital = HIT_STAKE, .targetKnowledge = 0}};
                const auto f1 = ev.testF1RetaliationResult(eval);
                expect(f1.minimaxTotal > 0 && !f1.deterredShooters.empty(),
                       "v5.11(l): mid-turn hasMoved Heavy Tank remains in F1 readyUnits and deters E0 striker");
            }
        }

        void testCaptureRiskPondPortAndEnemySiteDefense(ExpectFn expect)
        {
            // 1. Pond Port on same landmass must not hallucinate ferry surplus over settled futureClaimed properties.
            {
                static constexpr int W = 12, H = 6, FAC1_X = 1, POND_PORT_X = 5, SEA_X = 6, CITY1_X = 3, CITY2_X = 8;
                static constexpr int LOAD_ONE = 1, GRID_LAND = 0, GRID_SEA = 1;
                static constexpr double INF_VS_INF = 55.0;
                static constexpr MilliFunds NEXT_INC = 4'000'000, CURR_F = 4'000'000;
                const auto landGrid = makeGrid(W, H, [&](int x, int y) {
                    return (x == SEA_X && (y == 1 || y == 2)) ? IMPASSABLE_COST : 1;
                });
                const auto seaGrid = makeGrid(W, H, [&](int x, int y) {
                    const bool isPond = (x == POND_PORT_X && y == 1) || (x == SEA_X && (y == 1 || y == 2)) ||
                        (x == SEA_X + 1 && y == 1);
                    return isPond ? 1 : IMPASSABLE_COST;
                });
                ProductionModelInput in;
                in.horizonTurns = HORIZON_STD; in.width = W; in.height = H;
                in.currentFunds = CURR_F; in.nextTurnIncome = NEXT_INC;
                in.grids = {landGrid, seaGrid};
                const std::vector<double> infDmg{INF_VS_INF, 0.0};
                const std::vector<double> boatDmg{0.0, 0.0};
                ProductionUnitTemplate infTmpl = makeAvTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF, 1, 1, -1, true, true, infDmg);
                infTmpl.gridId = GRID_LAND;
                ProductionUnitTemplate boatTmpl = makeAvTmpl(QStringLiteral("BLACK_BOAT"), COST_BOAT, MP_BOAT, 0, 0, -1, false, false, boatDmg);
                boatTmpl.gridId = GRID_SEA; boatTmpl.isTransporter = true; boatTmpl.loadingPlace = LOAD_ONE;
                boatTmpl.unitType = static_cast<std::int32_t>(GameEnums::UnitType_Naval);
                boatTmpl.transportableTemplateIndices = {0}; boatTmpl.hasExplicitTransportList = true;
                in.templates = {infTmpl, boatTmpl};
                in.enemies = {{.tile = {W - 1, H - 1}, .gridId = GRID_LAND, .replacementCost = COST_INF,
                    .hp = static_cast<double>(UNIT_HP_STEPS), .movementPoints = MP_INF,
                    .minRange = 1, .maxRange = 1, .canMoveAndFire = true}};
                in.properties = {
                    {.tile = {CITY1_X, 1}, .income = INC_CITY, .owner = OwnerSign::Neutral, .claimedTurn = 2},
                    {.tile = {CITY2_X, 1}, .income = INC_CITY, .owner = OwnerSign::Neutral, .claimedTurn = IDX_3},
                };
                in.sites = {
                    {.tile = {FAC1_X, 1}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}},
                    {.tile = {POND_PORT_X, 1}, .owner = OwnerSign::Neutral, .buildingId = QStringLiteral("HARBOUR"), .buildableTemplateIndices = {1}},
                };
                UnifiedProductionModel model(std::move(in));
                const MilliFunds pondSurplus = model.siteCaptureProductionSurplus({POND_PORT_X, 1}, 2, HORIZON_STD);
                expect(pondSurplus == 0,
                       "v5.11(m): inland pond Harbour with foot-dominated land properties gets zero fake ferry surplus");
            }
            // 2. Defended enemy home Factory does not pull a lone Infantry away from an adjacent safe neutral City.
            {
                static constexpr int W = 12, H = 1, INF_X = 2, CITY_X = 1, WAIT_X = 3, EFAC_X = 9, ETANK_X = 8;
                static constexpr double TANK_VS_INF = 75.0;
                static constexpr MilliFunds NEXT_INC = 4'000'000;
                static constexpr qint32 ID_INF = 7501, ID_ETANK = 7502;
                static constexpr std::uint64_t SESS = 7500;
                auto loc = std::make_shared<CombatTerrain>(); loc->width = W; loc->height = H;
                loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                auto pInf = makePawn(ID_INF, {INF_X, 0}, MP_INF, COST_INF, false, false, 0, 0); pInf.capper = true;
                auto pEt = makePawn(ID_ETANK, {ETANK_X, 0}, MP_TANK, COST_TANK, true, false, 0, 0);
                loc->units = {pInf, pEt};
                loc->weapon = [](int a, int d, int dist) {
                    return (dist == 1 && a == 1 && d == 0) ? TANK_VS_INF : 0.0;
                };
                KnownUnit kInf = makeKnown({INF_X, 0}, 0, MP_INF, 1, 1, true, true, false);
                kInf.canCapture = true; kInf.captureRate = CAP_FULL;
                const auto k = BattlefieldKnowledge::forTest(W, H, {kInf, makeKnown({ETANK_X, 0}, 1, MP_TANK, 1, 1, true, true, false)});
                PropertyFacts cityP = makeProp(CITY_X, 0, NO_OWNER);
                PropertyFacts eFacP = makeProp(EFAC_X, 0, 1); eFacP.canProduce = true;
                const std::vector<PropertyFacts> props{cityP, eFacP};
                const auto field = PropertyStockDiagnosticFixture::line({
                    .width = W, .horizon = HORIZON_STD, .points = CAP_POINTS, .rate = CAP_FULL,
                    .movementPoints = MP_INF, .rowX = INF_X, .carried = 0,
                    .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                    .columns = {{.x = CITY_X, .income = INC_CITY, .owner = OwnerSign::Neutral},
                                {.x = EFAC_X, .income = INC_CITY, .owner = OwnerSign::Enemy}}});
                const std::vector<double> tankDmg{TANK_VS_INF};
                ProductionModelInput prodIn;
                prodIn.horizonTurns = HORIZON_STD; prodIn.width = W; prodIn.height = H;
                prodIn.nextTurnIncome = NEXT_INC; prodIn.grids = loc->grids;
                prodIn.templates = {makeAvTmpl(QStringLiteral("LIGHT_TANK"), COST_TANK, MP_TANK, 1, 1, -1, true, false, tankDmg)};
                prodIn.enemies = {{.tile = {ETANK_X, 0}, .gridId = 0, .replacementCost = COST_TANK,
                    .hp = static_cast<double>(UNIT_HP_STEPS), .movementPoints = MP_TANK,
                    .minRange = 1, .maxRange = 1, .canMoveAndFire = true}};
                prodIn.sites = {{.tile = {EFAC_X, 0}, .owner = OwnerSign::Enemy, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}}};
                UnifiedProductionModel prodModel(std::move(prodIn));

                CandidateBundle cCapCity = makePosCand(0, {INF_X, 0}, {CITY_X, 0}, COST_INF);
                cCapCity.bundle.path = {{INF_X, 0}, {CITY_X, 0}};
                cCapCity.bundle.components.push_back(captureComponent({
                    .income = {INC_CITY, INC_CITY}, .ownerBefore = OwnerSign::Neutral, .ownerAfter = OwnerSign::Ours, .turnsUntilOwned = 1}));
                CandidateBundle cMarchFac = makePosCand(0, {INF_X, 0}, {WAIT_X, 0}, COST_INF);
                cMarchFac.bundle.path = {{INF_X, 0}, {WAIT_X, 0}};
                const auto built = buildProb(SESS, {{ID_INF, {INF_X, 0}}}, {{0, ID_INF, {cCapCity, cMarchFac}}}, {0});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn(), &prodModel);
                const std::array<int, 1> chCity{0}, chMarch{1};
                const UnifiedTeamScore sCity = ev.evaluate(chCity), sMarch = ev.evaluate(chMarch);
                expect(sCity.valid && sMarch.valid && sCity.worstEconomicValue > sMarch.worstEconomicValue,
                       "v5.11(m): defended enemy Factory applies enemyDefCap so lone Infantry captures adjacent safe City");
                // 3. Class-4 endpoint-sensitive strategic interrupt V(t0, H) - V(t0 + d, H) is strictly less at late t0 than t0=0,
                //    and vanishes once t0 >= H - 1.
                static constexpr int LATE_BASE_TURN = 6, END_BASE_TURN = 9;
                ProductionModelInput stratIn;
                stratIn.horizonTurns = HORIZON_STD; stratIn.width = W; stratIn.height = H;
                stratIn.nextTurnIncome = NEXT_INC * 2; stratIn.grids = loc->grids;
                stratIn.templates = {makeAvTmpl(QStringLiteral("LIGHT_TANK"), COST_TANK, MP_TANK, 1, 1, -1, true, false, tankDmg)};
                stratIn.enemies = {
                    {.tile = {ETANK_X, 0}, .gridId = 0, .replacementCost = COST_TANK,
                     .hp = static_cast<double>(UNIT_HP_STEPS), .movementPoints = MP_TANK, .minRange = 1, .maxRange = 1, .canMoveAndFire = true},
                    {.tile = {ETANK_X + 1, 0}, .gridId = 0, .replacementCost = COST_TANK,
                     .hp = static_cast<double>(UNIT_HP_STEPS), .movementPoints = MP_TANK, .minRange = 1, .maxRange = 1, .canMoveAndFire = true},
                };
                stratIn.sites = {
                    {.tile = {CITY_X, 0}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}},
                    {.tile = {EFAC_X, 0}, .owner = OwnerSign::Neutral, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}},
                };
                UnifiedProductionModel stratModel(std::move(stratIn));
                const MilliFunds dEarly = stratModel.enemyCaptureInterruptStrategicValue({EFAC_X, 0}, 1, 1, HORIZON_STD);
                const MilliFunds dLate = stratModel.enemyCaptureInterruptStrategicValue({EFAC_X, 0}, LATE_BASE_TURN, 1, HORIZON_STD);
                const MilliFunds dEnd = stratModel.enemyCaptureInterruptStrategicValue({EFAC_X, 0}, END_BASE_TURN, 1, HORIZON_STD);
                expect(dEarly > dLate && dLate > 0 && dEnd == 0,
                       "v5.11(m): 4-arg enemyCaptureInterruptStrategicValue obeys Class-4 V(t0, H) - V(t0 + d, H)");
            }
        }
    } // namespace

    void run(ExpectFn expect)
    {
        testTurnSteppedMovementPhysics(expect); testChokepointWallCoverAndPullback(expect);
        testPreFireRepairAndTurnPlanOrder(expect); testHqCapperKillDominanceAndCascade(expect);
        testBounceVacateAndCapturePreservation(expect); testForwardRendezvousAndStaging(expect);
        testLateGameProductionPerfAndHorizonClamp(expect); testMultiGridWallCompPointerStability(expect);
        testMidTurnHasMovedInvariance(expect); testCaptureRiskPondPortAndEnemySiteDefense(expect);
    }
} // namespace V511RegressionTests
