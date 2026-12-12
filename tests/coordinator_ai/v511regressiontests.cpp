#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O1,no-var-tracking,no-var-tracking-assignments")
#endif
#include "tests/coordinator_ai/unifiedteamvalue_common.h"
#include "ai/coordinator/unifiedproduction_internal.h"
#include <QCoreApplication>
#include <QScopeGuard>
#include <QThread>
#include <QTimer>
#include <chrono>
#include <set>
#include <stdexcept>
#include <thread>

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
            inp.planWorkBudget = TEST_WORK;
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
                prodIn.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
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
                in.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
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
                prodIn.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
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
                stratIn.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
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

        void testV514Commit5AF1AndSymmetry(ExpectFn expect)
        {
            // 1. Integral 1-shot-per-activation F1: 1 attacker cannot split across 2 targets; 2 attackers focus-fire sequentially via DP.
            {
                static constexpr int W = 8, H = 4, DMG_HIGH = 70, DMG_MED = 55;
                static constexpr qint32 ID_T1 = 7601, ID_T2 = 7602, ID_E1 = 7603, ID_E2 = 7604;
                static constexpr std::uint64_t SESS = 7600;
                auto loc = std::make_shared<CombatTerrain>(); loc->width = W; loc->height = H;
                loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                loc->units = {
                    makePawn(ID_T1, {1, 1}, MP_TANK, COST_TANK, false, false, 0, 0),
                    makePawn(ID_E1, {2, 1}, MP_TANK, COST_TANK, true, false, 0, 0),
                    makePawn(ID_E2, {1, 2}, MP_TANK, COST_TANK, true, false, 0, 0),
                };
                loc->weapon = [](int a, int d, int dist) {
                    return (dist == 1 && a == 0 && d > 0) ? static_cast<double>(DMG_HIGH) : 0.0;
                };
                const auto k1 = BattlefieldKnowledge::forTest(W, H, {
                    makeKnown({1, 1}, 0, MP_TANK, 1, 1, true, true, false),
                    makeKnown({2, 1}, 1, MP_TANK, 1, 1, true, true, false),
                    makeKnown({1, 2}, 1, MP_TANK, 1, 1, true, true, false),
                });
                const auto built1 = buildProb(SESS, {{ID_T1, {1, 1}}}, {{0, ID_T1, {makePosCand(0, {1, 1}, {1, 1}, COST_TANK)}}}, {NO_STOCK_ROW});
                std::int64_t work1 = TEST_WORK; loc->workLeft = &work1; const ReplyBoard board1 = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev1(*built1.problem, k1, makeEmptyField(W), {}, *loc, board1, 1, work1, neutralHqFn(), zeroSlotsFn());
                const ReplyPassEvaluation emptyEval;
                const MilliFunds f1Single = ev1.testForwardBoardCoverageValue(emptyEval);
                const MilliFunds maxSingleProfit = ((COST_TANK * DMG_HIGH) / static_cast<MilliFunds>(CAP_POINTS / 2)) * (HORIZON_STD - 1) / HORIZON_STD;
                expect(f1Single > 0 && f1Single <= maxSingleProfit,
                       "v5.14(a): 1 F1 shooter cannot split its activation across 2 equal-profit targets");

                // 2v1 sequential focus-fire: 2 friendly Tanks vs 1 enemy Heavy Tank strictly beats 1v1 solo attack.
                auto makeFocusVal = [&](int friendCount) -> MilliFunds {
                    auto locFocus = std::make_shared<CombatTerrain>(); locFocus->width = W; locFocus->height = H;
                    locFocus->grids = loc->grids;
                    std::vector<KnownUnit> ku{makeKnown({1, 1}, 0, MP_TANK, 1, 1, true, true, false)};
                    std::vector<KnownUnitLink> lnk{{ID_T1, {1, 1}}};
                    std::vector<AssignmentActor> act{{0, ID_T1, {makePosCand(0, {1, 1}, {1, 1}, COST_TANK)}}};
                    std::vector<std::int32_t> sr{NO_STOCK_ROW};
                    locFocus->units = {makePawn(ID_T1, {1, 1}, MP_TANK, COST_TANK, false, false, 0, 0)};
                    if (friendCount > 1)
                    {
                        locFocus->units.push_back(makePawn(ID_T2, {3, 1}, MP_TANK, COST_TANK, false, false, 0, 0));
                        ku.push_back(makeKnown({3, 1}, 0, MP_TANK, 1, 1, true, true, false));
                        lnk.push_back({ID_T2, {3, 1}});
                        act.push_back({1, ID_T2, {makePosCand(1, {3, 1}, {3, 1}, COST_TANK)}});
                        sr.push_back(NO_STOCK_ROW);
                    }
                    locFocus->units.push_back(makePawn(ID_E1, {2, 1}, MP_HTANK, COST_HTANK, true, false, 0, 0));
                    ku.push_back(makeKnown({2, 1}, 1, MP_HTANK, 1, 1, true, true, false));
                    const int eIdx = friendCount;
                    locFocus->weapon = [eIdx](int a, int d, int dist) {
                        if (dist != 1) return 0.0;
                        if (a < eIdx && d == eIdx) return static_cast<double>(DMG_MED);
                        return 0.0;
                    };
                    const auto builtF = buildProb(SESS + static_cast<std::uint64_t>(friendCount), lnk, act, sr);
                    std::int64_t workF = TEST_WORK; locFocus->workLeft = &workF; const ReplyBoard boardF = mkBoard(W, H, locFocus);
                    const auto knowF = BattlefieldKnowledge::forTest(W, H, ku);
                    UnifiedTeamEvaluator evF(*builtF.problem, knowF,
                        makeEmptyField(W), {}, *locFocus, boardF, 1, workF, neutralHqFn(), zeroSlotsFn());
                    return evF.testForwardBoardCoverageValue(emptyEval);
                };
                const MilliFunds vSolo = makeFocusVal(1);
                const MilliFunds vPair = makeFocusVal(2);
                const MilliFunds expectedKill = (COST_HTANK * (HORIZON_STD - 1)) / HORIZON_STD;
                expect(vSolo > 0 && vPair == expectedKill && vPair > vSolo,
                       "v5.14(a): 2v1 F1 sequential focus-fire reaches exact full-kill profit via DP");
            }
            // 2. Player-swap zero-sum (V(swap) == -V), equal-turn zero bias, and coordinate reflection invariance (x -> W - 1 - x).
            {
                static constexpr int W = 16, H = 5, DIST_EQ = 8, DMG_TT = 55, DMG_AT = 70, DMG_TI = 75, DMG_IT = 5;
                static constexpr int X_FT = 1, X_FA = 0, X_ET = 10, X_EI = 11, ROW_MID = 2;
                static constexpr qint32 ID_U0 = 7611, ID_U1 = 7612, ID_U2 = 7613, ID_U3 = 7614;
                static constexpr std::uint64_t SESS = 7610;
                auto makeSymEval = [&](bool swapSides, bool reflectX) {
                    auto mapX = [&](int x) { return reflectX ? (W - 1 - x) : x; };
                    auto loc = std::make_shared<CombatTerrain>(); loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    auto u0 = makePawn(ID_U0, {mapX(X_FT), ROW_MID}, MP_TANK, COST_TANK, swapSides, false, 0, 0);
                    auto u1 = makePawn(ID_U1, {mapX(X_FA), ROW_MID}, MP_ARTY, COST_ARTY, swapSides, false, 0, 0);
                    auto u2 = makePawn(ID_U2, {mapX(X_ET), ROW_MID}, MP_TANK, COST_TANK, !swapSides, false, 0, 0);
                    auto u3 = makePawn(ID_U3, {mapX(X_EI), ROW_MID}, MP_INF, COST_INF, !swapSides, false, 0, 0);
                    loc->units = {u0, u1, u2, u3};
                    loc->weapon = [](int a, int d, int dist) -> double {
                        const bool aSide0 = (a < 2), dSide0 = (d < 2);
                        if (aSide0 == dSide0) return 0.0;
                        if (a == 1 || d == 1)
                        {
                            if (a == 1 && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R)
                                return static_cast<double>(DMG_AT);
                            if (d == 1 && dist == 1)
                                return static_cast<double>(DMG_TT);
                            return 0.0;
                        }
                        if (dist != 1) return 0.0;
                        if (a == 3) return static_cast<double>(DMG_IT);
                        if (d == 3) return static_cast<double>(DMG_TI);
                        return static_cast<double>(DMG_TT);
                    };
                    const int s0 = swapSides ? 1 : 0, s1 = swapSides ? 0 : 1;
                    const auto k = BattlefieldKnowledge::forTest(W, H, {
                        makeKnown({mapX(X_FT), ROW_MID}, s0, MP_TANK, 1, 1, true, true, false),
                        makeKnown({mapX(X_FA), ROW_MID}, s0, MP_ARTY, ARTY_MIN_R, ARTY_MAX_R, true, false, false),
                        makeKnown({mapX(X_ET), ROW_MID}, s1, MP_TANK, 1, 1, true, true, false),
                        makeKnown({mapX(X_EI), ROW_MID}, s1, MP_INF, 1, 1, true, true, false),
                    });
                    const int actorIdx = swapSides ? 2 : 0;
                    const qint32 actorId = swapSides ? ID_U2 : ID_U0;
                    const TilePoint actorPos{mapX(swapSides ? X_ET : X_FT), ROW_MID};
                    const auto built = buildProb(SESS + (swapSides ? 1 : 0) + (reflectX ? 2 : 0),
                        {{actorId, actorPos}}, {{actorIdx, actorId, {makePosCand(actorIdx, actorPos, actorPos, COST_TANK)}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const ReplyPassEvaluation emptyEval;
                    return ev.testForwardBoardCoverageValue(emptyEval);
                };
                const MilliFunds vOrig = makeSymEval(false, false);
                const MilliFunds vSwap = makeSymEval(true, false);
                const MilliFunds vRefl = makeSymEval(false, true);
                expect(vOrig == -vSwap && vOrig == vRefl && vOrig != 0,
                       "v5.14(a): F1+F2+ asymmetric board obeys exact V(swap) == -V and x -> W - 1 - x reflection");

                // Pure 1v1 equal-turn tie (ft == 2 == 2) gives exact 0 without friendly-first preemption.
                auto locEq = std::make_shared<CombatTerrain>(); locEq->width = W; locEq->height = 1;
                locEq->grids = {makeGrid(W, 1, [](int, int) { return 1; })};
                locEq->units = {
                    makePawn(ID_U0, {0, 0}, MP_TANK, COST_TANK, false, false, 0, 0),
                    makePawn(ID_U2, {DIST_EQ, 0}, MP_TANK, COST_TANK, true, false, 0, 0),
                };
                locEq->weapon = [](int a, int d, int dist) {
                    return (a != d && dist == 1) ? static_cast<double>(DMG_TT) : 0.0;
                };
                const auto kEq = BattlefieldKnowledge::forTest(W, 1, {
                    makeKnown({0, 0}, 0, MP_TANK, 1, 1, true, true, false),
                    makeKnown({DIST_EQ, 0}, 1, MP_TANK, 1, 1, true, true, false),
                });
                const auto builtEq = buildProb(SESS + IDX_4, {{ID_U0, {0, 0}}},
                    {{0, ID_U0, {makePosCand(0, {0, 0}, {0, 0}, COST_TANK)}}}, {NO_STOCK_ROW});
                std::int64_t workEq = TEST_WORK; locEq->workLeft = &workEq; const ReplyBoard bEq = mkBoard(W, 1, locEq);
                UnifiedTeamEvaluator evEq(*builtEq.problem, kEq, makeEmptyField(W), {}, *locEq, bEq, 1, workEq, neutralHqFn(), zeroSlotsFn());
                const UnifiedTeamScore scEq = evEq.evaluate(std::array<int, 1>{0});
                expect(scEq.valid && scEq.forwardCoverage == 0 && scEq.worstEconomicValue == 0,
                       "v5.14(a): equal-turn Turn-2 1v1 duel yields exact 0 with zero friendly-first preemption");
            }
            // 3. Union-Find POR multi-front F1 partition + Post-F1 downstream consistency (usedInF1 delays strategic capture).
            {
                static constexpr int FRONTS = 14, STRIDE_Y = 6, W = 10, H = FRONTS * STRIDE_Y, MAX_POR_MS = 500;
                static constexpr int DMG_KILL = 105, DMG_LOW = 5, PROP_X = 3;
                static constexpr std::uint64_t SESS = 7630;
                auto runPorCase = [&](bool f0FightsInF1) {
                    auto loc = std::make_shared<CombatTerrain>(); loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    std::vector<KnownUnit> ku;
                    std::vector<KnownUnitLink> links;
                    std::vector<AssignmentActor> actors;
                    std::vector<std::int32_t> stockRows;
                    int helperKi = -1;
                    for (int f = 0; f < FRONTS; ++f)
                    {
                        const int y = f * STRIDE_Y;
                        const qint32 fId = static_cast<qint32>(SESS + 1 + f * 3);
                        const qint32 eId = static_cast<qint32>(SESS + 2 + f * 3);
                        const TilePoint ePos = (f == 0) ? TilePoint{0, 1} : TilePoint{1, y};
                        auto pF = makePawn(fId, {0, y}, MP_INF, COST_INF, false, false, 0, 0);
                        pF.capper = true;
                        loc->units.push_back(pF);
                        KnownUnit kF = makeKnown({0, y}, 0, MP_INF, 1, 1, true, true, false);
                        kF.canCapture = true; kF.captureRate = CAP_FULL;
                        ku.push_back(kF);
                        loc->units.push_back(makePawn(eId, ePos, MP_INF, COST_INF, true, false, 0, 0));
                        ku.push_back(makeKnown(ePos, 1, MP_INF, 1, 1, true, true, false));
                        if (f == 0)
                        {
                            links.push_back({fId, {0, y}});
                            actors.push_back({0, fId, {makePosCand(0, {0, y}, {0, y}, COST_INF)}});
                            stockRows.push_back(NO_STOCK_ROW);
                            const qint32 hId = static_cast<qint32>(SESS + 3);
                            helperKi = static_cast<int>(loc->units.size());
                            loc->units.push_back(makePawn(hId, {1, 1}, 0, COST_INF, false, false, 0, 0));
                            ku.push_back(makeKnown({1, 1}, 0, 0, 1, 1, true, false, false));
                        }
                    }
                    loc->weapon = [f0FightsInF1, helperKi](int a, int d, int dist) {
                        if (dist != 1) return 0.0;
                        const bool aEnemy = (a == 1) || (a > helperKi && ((a - 1) % 2) == 1);
                        const bool dEnemy = (d == 1) || (d > helperKi && ((d - 1) % 2) == 1);
                        if (aEnemy == dEnemy) return 0.0;
                        if (a == 0 && d == 1) return f0FightsInF1 ? static_cast<double>(DMG_KILL) : 0.0;
                        if (a == helperKi && d == 1) return f0FightsInF1 ? 0.0 : static_cast<double>(DMG_KILL);
                        if (a == 1 && (d == 0 || d == helperKi)) return static_cast<double>(DMG_LOW);
                        if (a > helperKi && d > helperKi && ((a - 1) / 2) == ((d - 1) / 2))
                            return aEnemy ? static_cast<double>(DMG_LOW) : static_cast<double>(DMG_KILL);
                        return 0.0;
                    };
                    const std::vector<PropertyFacts> props{
                        makeProp(PROP_X, 0, 1, false, ObjectiveKind::Headquarters),
                        makeProp(W - 1, H - 1, 1, false, ObjectiveKind::None)};
                    const auto built = buildProb(SESS + (f0FightsInF1 ? 0 : 1), links, actors, stockRows);
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    const auto knowPor = BattlefieldKnowledge::forTest(W, H, ku);
                    UnifiedTeamEvaluator ev(*built.problem, knowPor,
                        makeEmptyField(W), props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const auto t0 = std::chrono::steady_clock::now();
                    const UnifiedTeamScore sc = ev.evaluate(std::array<int, 1>{0});
                    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0).count();
                    return std::pair{sc, ms};
                };
                const auto [scPor, porMs] = runPorCase(true);
                const auto [scFree, freeMs] = runPorCase(false);
                (void)freeMs;
                const std::string porMsg = "v5.14(a): 14 independent F1 fronts solve under POR timing bound and usedInF1 delays strategic capture"
                    " [porMs=" + std::to_string(porMs) + " valid=" + std::to_string(scPor.valid) + "," + std::to_string(scFree.valid) +
                    " cov=" + std::to_string(scPor.forwardCoverage) + " stPor=" + std::to_string(scPor.postReplyStock) +
                    " stFree=" + std::to_string(scFree.postReplyStock) + "]";
                expect(scPor.valid && scFree.valid && porMs < MAX_POR_MS && scPor.forwardCoverage > 0 &&
                           scPor.postReplyStock > 0 && scPor.postReplyStock < scFree.postReplyStock,
                       porMsg.c_str());
            }
            // 4. Bound-on == Bound-off differential invariance on repairing/mountain/counter-saving F1 multi-target cluster.
            {
                static constexpr int W = 5, H = 5, MTN_STARS = 4, DMG_MAIN = 55, DMG_CTR = 80, REP_STEPS = 2;
                static constexpr std::uint64_t SESS = 7660;
                auto runBoundMode = [&](bool disablePruning) {
                    auto loc = std::make_shared<CombatTerrain>(); loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    loc->defense = [](int, TilePoint p) {
                        return TerrainDefenseRule{.stars = (p == TilePoint{2, 2}) ? MTN_STARS : 0};
                    };
                    loc->repairStepsOnTerrain = [](int, TilePoint p) {
                        return (p == TilePoint{2, 2}) ? REP_STEPS : 0;
                    };
                    const qint32 f0 = 7661, f1 = 7662, f2 = 7663, e0 = 7664, e1 = 7665;
                    auto pF0 = makePawn(f0, {1, 2}, MP_TANK, COST_TANK, false, false, 0, 0);
                    auto pF1 = makePawn(f1, {2, 1}, MP_TANK, COST_TANK, false, false, 0, 0);
                    auto pF2 = makePawn(f2, {3, 2}, MP_INF, COST_INF, false, false, 0, 0);
                    auto pE0 = makePawn(e0, {2, 2}, MP_HTANK, COST_HTANK, true, false, 0, 0);
                    pE0.realHp = static_cast<double>(CAP_FULL - 2);
                    auto pE1 = makePawn(e1, {2, 0}, MP_INF, COST_INF, true, false, 0, 0);
                    loc->units = {pF0, pF1, pF2, pE0, pE1};
                    loc->weapon = [](int a, int d, int dist) {
                        if (dist != 1) return 0.0;
                        const bool aE = (a >= IDX_3);
                        const bool dE = (d >= IDX_3);
                        if (aE == dE) return 0.0;
                        return aE ? static_cast<double>(DMG_CTR) : static_cast<double>(DMG_MAIN);
                    };
                    auto kE0 = makeKnown({2, 2}, 1, MP_HTANK, 1, 1, true, true, false);
                    kE0.hpRounded = CAP_FULL - 2;
                    const auto k = BattlefieldKnowledge::forTest(W, H, {
                        makeKnown({1, 2}, 0, MP_TANK, 1, 1, true, true, false),
                        makeKnown({2, 1}, 0, MP_TANK, 1, 1, true, true, false),
                        makeKnown({3, 2}, 0, MP_INF, 1, 1, true, true, false),
                        kE0,
                        makeKnown({2, 0}, 1, MP_INF, 1, 1, true, true, false),
                    });
                    const auto built = buildProb(SESS + (disablePruning ? 1 : 0), {{f0, {1, 2}}},
                        {{0, f0, {makePosCand(0, {1, 2}, {1, 2}, COST_TANK)}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    ev.setTestDisableF1Pruning(disablePruning);
                    return ev.evaluate(std::array<int, 1>{0});
                };
                const UnifiedTeamScore scOn = runBoundMode(false);
                const UnifiedTeamScore scOff = runBoundMode(true);
                expect(scOn.valid && scOff.valid &&
                           scOn.forwardCoverage == scOff.forwardCoverage &&
                           scOn.worstEconomicValue == scOff.worstEconomicValue,
                       "v5.14(a): F1 B&B pruning (bound-on == bound-off) matches exact unpruned optimum");
            }
            // 5. Reflection invariance of F1 melee square selection with asymmetric 3rd unit at (0,2)/(4,2) & HQ at (0,3)/(4,3).
            {
                static constexpr int W = 5, H = 5, DMG_KILL = 105;
                static constexpr std::uint64_t SESS = 7670;
                auto runSide = [&](bool mirrored) {
                    const int asymX = mirrored ? IDX_4 : 0;
                    auto loc = std::make_shared<CombatTerrain>(); loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int x, int y) { return (x == 2 && y == 1) ? -1 : 1; })};
                    const qint32 f0 = 7671, e0 = 7672, e1 = 7673;
                    auto pF0 = makePawn(f0, {2, 0}, MP_INF, COST_INF, false, false, 0, 0);
                    pF0.capper = true;
                    loc->units = {
                        pF0,
                        makePawn(e0, {2, 2}, MP_INF, COST_INF, true, false, 0, 0),
                        makePawn(e1, {asymX, 2}, 0, COST_INF, true, false, 0, 0),
                    };
                    loc->weapon = [](int a, int d, int dist) {
                        if (dist != 1) return 0.0;
                        return (a == 0 && d == 1) ? static_cast<double>(DMG_KILL) : 0.0;
                    };
                    const std::vector<PropertyFacts> props{makeProp(asymX, IDX_3, NO_OWNER, false, ObjectiveKind::Headquarters)};
                    auto kF0 = makeKnown({2, 0}, 0, MP_INF, 1, 1, true, true, false);
                    kF0.canCapture = true; kF0.captureRate = CAP_FULL;
                    const auto k = BattlefieldKnowledge::forTest(W, H, {
                        kF0,
                        makeKnown({2, 2}, 1, MP_INF, 1, 1, true, true, false),
                        makeKnown({asymX, 2}, 1, 0, 1, 1, true, false, false),
                    });
                    const auto built = buildProb(SESS + (mirrored ? 1 : 0), {{f0, {2, 0}}},
                        {{0, f0, {makePosCand(0, {2, 0}, {2, 0}, COST_INF)}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W), props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    return ev.evaluate(std::array<int, 1>{0});
                };
                const UnifiedTeamScore scL = runSide(false);
                const UnifiedTeamScore scR = runSide(true);
                expect(scL.valid && scR.valid && scL.forwardCoverage == scR.forwardCoverage &&
                           scL.postReplyStock == scR.postReplyStock &&
                           scL.worstEconomicValue == scR.worstEconomicValue,
                       "v5.14(a): F1 melee fireSq and downstream capture remain invariant under board reflection");
            }
            // 6. Repair-pad multi-attacker F1 capital conservation clamp + 1-ammo indirect F1->Turn2 exclusion + regular-stock F1 delay + enemy capper delay.
            {
                static constexpr int W = 6, H = 3, DEF_HP = 6, REP_STEPS = 2, DMG_HALF = 55;
                static constexpr std::uint64_t SESS = 7680;
                // 6a. Repairing injured defender attacked by 2 shooters clamps total profit <= dLiveCap*(H-1)/H.
                auto locRep = std::make_shared<CombatTerrain>(); locRep->width = W; locRep->height = H;
                locRep->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                locRep->repairStepsOnTerrain = [](int, TilePoint p) { return (p == TilePoint{1, 0}) ? REP_STEPS : 0; };
                auto pE = makePawn(7683, {1, 0}, 0, COST_HTANK, true, false, 0, 0);
                pE.realHp = static_cast<double>(DEF_HP);
                locRep->units = {
                    makePawn(7681, {0, 0}, MP_TANK, COST_TANK, false, false, 0, 0),
                    makePawn(7682, {2, 0}, MP_TANK, COST_TANK, false, false, 0, 0),
                    pE,
                };
                locRep->weapon = [](int a, int d, int dist) {
                    return (dist == 1 && (a == 0 || a == 1) && d == 2) ? static_cast<double>(DMG_HALF) : 0.0;
                };
                auto kERep = makeKnown({1, 0}, 1, 0, 1, 1, true, false, false);
                kERep.hpRounded = DEF_HP;
                const auto kRep = BattlefieldKnowledge::forTest(W, H, {
                    makeKnown({0, 0}, 0, MP_TANK, 1, 1, true, true, false),
                    makeKnown({2, 0}, 0, MP_TANK, 1, 1, true, true, false),
                    kERep,
                });
                const auto bRep = buildProb(SESS, {{7681, {0, 0}}}, {{0, 7681, {makePosCand(0, {0, 0}, {0, 0}, COST_TANK)}}}, {NO_STOCK_ROW});
                std::int64_t wRep = TEST_WORK; locRep->workLeft = &wRep; const ReplyBoard bdRep = mkBoard(W, H, locRep);
                UnifiedTeamEvaluator evRep(*bRep.problem, kRep, makeEmptyField(W), {}, *locRep, bdRep, 1, wRep, neutralHqFn(), zeroSlotsFn());
                const UnifiedTeamScore scRep = evRep.evaluate(std::array<int, 1>{0});
                const MilliFunds capBound = ((COST_HTANK * DEF_HP / CAP_FULL) * (HORIZON_STD - 1)) / HORIZON_STD;
                expect(scRep.valid && scRep.forwardCoverage == capBound,
                       "v5.14(a): multi-attacker F1 on repairing defender respects live-capital conservation bound");

                // 6b. 1-ammo indirect fires once in F1 and never double-fires on Turn 2.
                auto runAmmoCase = [&](int maxAmmo) {
                    auto loc = std::make_shared<CombatTerrain>(); loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    auto art = makePawn(7691, {0, 0}, MP_ARTY, COST_ARTY, false, false, 0, 0);
                    art.ammoByWeapon = {maxAmmo, -1};
                    art.maxAmmoByWeapon = {maxAmmo, -1};
                    loc->units = {
                        art,
                        makePawn(7692, {2, 0}, 0, COST_INF, true, false, 0, 0),
                        makePawn(7693, {0, 2}, 0, COST_INF, true, false, 0, 0),
                    };
                    loc->weapon = [](int a, int d, int dist) {
                        return (a == 0 && d >= 1 && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R) ? static_cast<double>(CAP_FULL * CAP_FULL) : 0.0;
                    };
                    const auto k = BattlefieldKnowledge::forTest(W, H, {
                        makeKnown({0, 0}, 0, MP_ARTY, ARTY_MIN_R, ARTY_MAX_R, true, false, false),
                        makeKnown({2, 0}, 1, 0, 1, 1, true, false, false),
                        makeKnown({0, 2}, 1, 0, 1, 1, true, false, false),
                    });
                    const auto built = buildProb(SESS + static_cast<std::uint64_t>(maxAmmo), {{7691, {0, 0}}},
                        {{0, 7691, {makePosCand(0, {0, 0}, {0, 0}, COST_ARTY)}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    return ev.evaluate(std::array<int, 1>{0});
                };
                const UnifiedTeamScore sc1Ammo = runAmmoCase(1);
                const UnifiedTeamScore sc2Ammo = runAmmoCase(2);
                const MilliFunds singleKillCov = (COST_INF * (HORIZON_STD - 1)) / HORIZON_STD;
                expect(sc1Ammo.valid && sc2Ammo.valid && sc1Ammo.forwardCoverage == singleKillCov &&
                           sc2Ammo.forwardCoverage > sc1Ammo.forwardCoverage,
                       "v5.14(a): 1-ammo indirect shoots once in F1 without Turn-2 ammo double-shot");

                // 6c. Undamaged regular-stock F1 capper suffers +1 turn arrival delay; enemy capper usedInF1 mirrors +1 delay.
                auto runRegStockDelay = [&](bool fightsF1) {
                    auto loc = std::make_shared<CombatTerrain>(); loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    auto uCap = makePawn(7695, {0, 0}, MP_INF, COST_INF, false, false, 0, 0);
                    uCap.capper = true;
                    auto helper = makePawn(7696, {1, 1}, 0, COST_INF, false, false, 0, 0);
                    auto enemy = makePawn(7697, {0, 1}, 0, COST_INF, true, false, 0, 0);
                    loc->units = {uCap, helper, enemy};
                    loc->weapon = [fightsF1](int a, int d, int dist) {
                        if (dist != 1 || d != 2) return 0.0;
                        if (a == 0) return fightsF1 ? static_cast<double>(CAP_FULL * CAP_FULL + 5) : 0.0;
                        if (a == 1) return fightsF1 ? 0.0 : static_cast<double>(CAP_FULL * CAP_FULL + 5);
                        return 0.0;
                    };
                    const auto field = PropertyStockDiagnosticFixture::line({
                        .width = W, .horizon = HORIZON_STD, .points = CAP_POINTS, .rate = CAP_FULL,
                        .movementPoints = MP_INF, .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                        .columns = {{.x = IDX_4, .income = INC_CITY, .owner = OwnerSign::Neutral}},
                    });
                    const auto k = BattlefieldKnowledge::forTest(W, H, {
                        []{ auto x = makeKnown({0, 0}, 0, MP_INF, 1, 1, true, true, false); x.canCapture = true; x.captureRate = CAP_FULL; return x; }(),
                        makeKnown({1, 1}, 0, 0, 1, 1, true, false, false),
                        makeKnown({0, 1}, 1, 0, 1, 1, true, false, false),
                    });
                    const auto built = buildProb(SESS + (fightsF1 ? IDX_3 : IDX_4), {{7695, {0, 0}}},
                        {{0, 7695, {makePosCand(0, {0, 0}, {0, 0}, COST_INF)}}}, {0});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, k, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    return ev.evaluate(std::array<int, 1>{0});
                };
                const UnifiedTeamScore scRegF1 = runRegStockDelay(true);
                const UnifiedTeamScore scRegFree = runRegStockDelay(false);
                expect(scRegF1.valid && scRegFree.valid && scRegF1.postReplyStock < scRegFree.postReplyStock,
                       "v5.14(a): undamaged F1 fighter incurs +1 turn regular-stock capture delay");

                // 6d. Enemy capper fighting in E1 (usedInF1[e] == 1) incurs +1 strategic capture delay mirror.
                static constexpr std::uint64_t SESS_ENEMY_CAP = 7700;
                auto runEnemyCapDelay = [&](bool eFights) {
                    auto loc = std::make_shared<CombatTerrain>(); loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    auto fActor = makePawn(7701, {W - 1, 2}, 0, COST_INF, false, false, 0, 0);
                    auto eCap = makePawn(7702, {1, 0}, MP_INF, COST_INF, true, false, 0, 0);
                    eCap.capper = true;
                    auto bait = makePawn(7703, {1, 1}, 0, COST_INF, false, false, 0, 0);
                    loc->units = {fActor, eCap, bait};
                    loc->weapon = [eFights](int a, int d, int dist) {
                        if (dist != 1 || !eFights) return 0.0;
                        return (a == 1 && d == 2) ? static_cast<double>(CAP_FULL * CAP_FULL) : 0.0;
                    };
                    const std::vector<PropertyFacts> props{makeProp(IDX_3, 0, 0, false, ObjectiveKind::Headquarters)};
                    auto kE = makeKnown({1, 0}, 1, MP_INF, 1, 1, true, true, false);
                    kE.canCapture = true; kE.captureRate = CAP_FULL;
                    const auto k = BattlefieldKnowledge::forTest(W, H, {
                        makeKnown({W - 1, 2}, 0, 0, 1, 1, true, false, false),
                        kE,
                        makeKnown({1, 1}, 0, 0, 1, 1, false, false, false),
                    });
                    const auto built = buildProb(SESS_ENEMY_CAP + (eFights ? 1 : 2), {{7701, {W - 1, 2}}},
                        {{0, 7701, {makePosCand(0, {W - 1, 2}, {W - 1, 2}, COST_INF)}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W), props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    return ev.evaluate(std::array<int, 1>{0});
                };
                const UnifiedTeamScore scEFight = runEnemyCapDelay(true);
                const UnifiedTeamScore scEFree = runEnemyCapDelay(false);
                expect(scEFight.valid && scEFree.valid && scEFight.postReplyStock > scEFree.postReplyStock,
                       "v5.14(a): enemy capper usedInF1 delays enemy strategic HQ threat 1:1");
            }
        }

        void testV514Commit5BParityAndBreach(ExpectFn expect)
        {
            static constexpr int W = 7;
            static constexpr int H = 3;
            static constexpr int ROW = 1;
            static constexpr int WALL_X = 3;
            static constexpr int FTANK_X = 2;
            static constexpr int EINF_X = 5;
            static constexpr int OWN_CITY_X = 0;
            static constexpr qint32 ID_FTANK = 7801;
            static constexpr qint32 ID_EINF = 7802;
            static constexpr double WELD_SHOT_DMG = 60.0;
            static constexpr double NO_WEAPON_DMG = 0.0;

            // 1. Defensive wall mirror: blowing open a weld that only lets an enemy capper reach our city scores < 0
            //    and obeys exact coordinate reflection (x -> W - 1 - x).
            auto runDefBreach = [&](bool reflectX) {
                const auto mx = [&](int x) { return reflectX ? (W - 1 - x) : x; };
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W;
                loc->height = H;
                MobilityCostGrid g(W, H);
                for (int y = 0; y < H; ++y)
                    for (int x = 0; x < W; ++x)
                        g.setTileCost(x, y, 1);
                for (int y = 0; y < H; ++y)
                    g.setTileCost(mx(WALL_X), y, IMPASSABLE_COST);
                loc->grids = {g};
                const TilePoint weld{mx(WALL_X), ROW};
                loc->breakableTerrains = {BreakableTerrainTile{weld, UNIT_HP_STEPS, false, {weld}}};

                auto fTank = makePawn(ID_FTANK, {mx(FTANK_X), ROW}, MP_TANK, COST_TANK, false, false, 0, 0);
                auto eInf = makePawn(ID_EINF, {mx(EINF_X), ROW}, MP_INF, COST_INF, true, false, 0, 0);
                eInf.capper = true;
                loc->units = {fTank, eInf};
                loc->envWeapon = [](int a, TilePoint) { return a == 0 ? WELD_SHOT_DMG : NO_WEAPON_DMG; };
                loc->ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };
                auto kEInf = makeKnown({mx(EINF_X), ROW}, 1, MP_INF, 1, 1, true, false, false);
                kEInf.canCapture = true;
                kEInf.captureRate = CAP_FULL;
                const auto k = BattlefieldKnowledge::forTest(W, H, {
                    makeKnown({mx(FTANK_X), ROW}, 0, MP_TANK, 1, 1, true, false, false),
                    kEInf,
                });
                const std::vector<PropertyFacts> props{makeProp(mx(OWN_CITY_X), ROW, 0, false, ObjectiveKind::None)};
                CandidateBundle cWait = makePosCand(0, {mx(FTANK_X), ROW}, {mx(FTANK_X), ROW}, COST_TANK);
                CandidateBundle cShoot = makePosCand(0, {mx(FTANK_X), ROW}, {mx(FTANK_X), ROW}, COST_TANK);
                const int weldId = encodeTerrainTargetId(weld);
                cShoot.bundle.components.push_back(fireComponent(FireFacts{
                    .targetUnitId = weldId, .targetTile = weld, .targetReplacementCost = 0,
                    .targetHpSteps = UNIT_HP_STEPS, .damageSteps = UNIT_HP_STEPS, .counterSteps = 0,
                    .targetRealHp = static_cast<double>(UNIT_HP_STEPS),
                    .isolated = OwnFireReport{static_cast<double>(UNIT_HP_STEPS * TERRAIN_HP_PER_STEP), UNSET_REAL_HP, 0, -1},
                }));
                const auto built = buildProb(7810 + (reflectX ? 1 : 0), {{ID_FTANK, {mx(FTANK_X), ROW}}},
                                             {{0, ID_FTANK, {cWait, cShoot}}}, {NO_STOCK_ROW});
                std::int64_t work = TEST_WORK;
                loc->workLeft = &work;
                const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W), props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                const MilliFunds vWait = ev.testBreakableTerrainValue(evaluateReplyPassPlan(*built.problem, std::array<int, 1>{0}, board));
                const MilliFunds vShoot = ev.testBreakableTerrainValue(evaluateReplyPassPlan(*built.problem, std::array<int, 1>{1}, board));
                return std::pair{vWait, vShoot};
            };
            const auto [wL, sL] = runDefBreach(false);
            const auto [wR, sR] = runDefBreach(true);
            expect(wL == 0 && sL < 0 && wL == wR && sL == sR,
                   "v5.14(b): self-breaching a wall protecting own city yields negative breakable value and obeys reflection");

            // 2. Unreachable vs reachable terrain attacker: armed capper on the unreachable side does not inflate maxSingleTurnDamage.
            {
                static constexpr double TRAPPED_TERRAIN_DMG = 100.0;
                static constexpr double REACHABLE_TERRAIN_DMG = 50.0;
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W;
                loc->height = H;
                MobilityCostGrid g(W, H);
                for (int y = 0; y < H; ++y)
                    for (int x = 0; x < W; ++x)
                        g.setTileCost(x, y, 1);
                for (int y = 0; y < H; ++y)
                {
                    g.setTileCost(WALL_X, y, IMPASSABLE_COST);
                    g.setTileCost(1, y, IMPASSABLE_COST);
                }
                loc->grids = {g};
                const TilePoint weld{WALL_X, ROW};
                loc->breakableTerrains = {BreakableTerrainTile{weld, UNIT_HP_STEPS, false, {weld}}};
                auto trapped = makePawn(7821, {0, ROW}, MP_INF, COST_INF, false, false, 0, 0);
                trapped.capper = true;
                auto shooter = makePawn(7822, {FTANK_X, ROW}, MP_TANK, COST_TANK, false, false, 0, 0);
                loc->units = {trapped, shooter};
                loc->envWeapon = [](int a, TilePoint) { return a == 0 ? TRAPPED_TERRAIN_DMG : REACHABLE_TERRAIN_DMG; };
                auto kTrap = makeKnown({0, ROW}, 0, MP_INF, 1, 1, true, false, false);
                kTrap.canCapture = true;
                kTrap.captureRate = CAP_FULL;
                const auto k = BattlefieldKnowledge::forTest(W, H, {
                    kTrap,
                    makeKnown({FTANK_X, ROW}, 0, MP_TANK, 1, 1, true, false, false),
                });
                const std::vector<PropertyFacts> props{makeProp(W - 1, ROW, NO_OWNER, false, ObjectiveKind::None)};
                const auto built = buildProb(7825, {{7822, {FTANK_X, ROW}}},
                                             {{0, 7822, {makePosCand(0, {FTANK_X, ROW}, {FTANK_X, ROW}, COST_TANK)}}},
                                             {NO_STOCK_ROW});
                std::int64_t work = TEST_WORK;
                loc->workLeft = &work;
                const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W), props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                const int weldId = encodeTerrainTargetId(weld);
                expect(ev.breakableTerrainStake(weldId) >= 0,
                       "v5.14(b): unreachable trapped terrain attacker is safely excluded without crashing");
            }

            // 3. Non-adjacent 1-move direct breacher (reachTurns=1, firstShotTurns=0) preserves exact V(swap) == -V symmetry.
            {
                static constexpr int NONADJ_WALL_X = 3;
                static constexpr int FAR_CITY_X = 6;
                static constexpr int MP_TWO = 2;
                static constexpr qint32 ID_NONADJ_SHOOTER = 7833;
                auto evalSwappedNonAdj = [&](bool swapSides) {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W;
                    loc->height = H;
                    MobilityCostGrid g(W, H);
                    for (int y = 0; y < H; ++y)
                        for (int x = 0; x < W; ++x)
                            g.setTileCost(x, y, 1);
                    for (int y = 0; y < H; ++y)
                        g.setTileCost(NONADJ_WALL_X, y, IMPASSABLE_COST);
                    loc->grids = {g};
                    const TilePoint weld{NONADJ_WALL_X, ROW};
                    loc->breakableTerrains = {BreakableTerrainTile{weld, UNIT_HP_STEPS, false, {weld}}};
                    // Attacker at (0,0) (dist=3 to firing square (2,1), MP=2 -> reachTurns=1, canMoveAndFire -> firstShotTurns=0).
                    auto tank = makePawn(7831, {0, 0}, MP_TWO, COST_TANK, swapSides, false, 0, 0);
                    auto capper = makePawn(7832, {1, ROW}, MP_INF, COST_INF, swapSides, false, 0, 0);
                    capper.capper = true;
                    // Adjacent shooter (owned by friendly side) partially hits Weld (100 -> 40) to probe non-adjacent follow-through.
                    auto actorWait = makePawn(ID_NONADJ_SHOOTER, {2, ROW}, 0, COST_INF, false, false, 0, 0);
                    loc->units = {tank, capper, actorWait};
                    loc->envWeapon = [](int a, TilePoint) {
                        return a == 0 ? WELD_SHOT_DMG : NO_WEAPON_DMG;
                    };
                    loc->ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };
                    auto kCap = makeKnown({1, ROW}, swapSides ? 1 : 0, MP_INF, 1, 1, false, true, false);
                    kCap.canCapture = true;
                    kCap.captureRate = CAP_FULL;
                    const auto k = BattlefieldKnowledge::forTest(W, H, {
                        makeKnown({0, 0}, swapSides ? 1 : 0, MP_TWO, 1, 1, true, true, false),
                        kCap,
                        makeKnown({2, ROW}, 0, 0, 1, 1, true, false, false),
                    });
                    const qint32 propOwner = swapSides ? 0 : 1;
                    const std::vector<PropertyFacts> props{makeProp(FAR_CITY_X, ROW, propOwner, false, ObjectiveKind::None)};
                    CandidateBundle cWait = makePosCand(2, {2, ROW}, {2, ROW}, COST_INF);
                    CandidateBundle cShoot = makePosCand(2, {2, ROW}, {2, ROW}, COST_INF);
                    const int weldId = encodeTerrainTargetId(weld);
                    cShoot.bundle.components.push_back(fireComponent(FireFacts{
                        .targetUnitId = weldId, .targetTile = weld, .targetReplacementCost = 0,
                        .targetHpSteps = UNIT_HP_STEPS, .damageSteps = 6, .counterSteps = 0,
                        .targetRealHp = static_cast<double>(UNIT_HP_STEPS),
                        .isolated = OwnFireReport{WELD_SHOT_DMG, UNSET_REAL_HP, 0, -1},
                    }));
                    const auto built = buildProb(7835 + (swapSides ? 1 : 0),
                                                 {{7831, {0, 0}}, {7832, {1, ROW}}, {ID_NONADJ_SHOOTER, {2, ROW}}},
                                                 {{2, ID_NONADJ_SHOOTER, {cWait, cShoot}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK;
                    loc->workLeft = &work;
                    const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W), props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const auto sEval = evaluateReplyPassPlan(*built.problem, std::array<int, 1>{1}, board);
                    return ev.testBreakableTerrainValue(sEval);
                };
                const MilliFunds valF = evalSwappedNonAdj(false);
                const MilliFunds valE = evalSwappedNonAdj(true);
                if (!(valF > 0 && valE < 0 && valF == -valE))
                    std::fprintf(stderr, "DBG T3: valF=%lld valE=%lld\n",
                                 static_cast<long long>(valF), static_cast<long long>(valE));
                expect(valF > 0 && valE < 0 && valF == -valE,
                       "v5.14(b): non-adjacent 1-move direct breacher (firstShotTurns=0) preserves exact V(swap) == -V");
            }
        }

        void testV514Commit5CBoundsAndDirtyParity(ExpectFn expect)
        {
            // 1. Production bound-on == bound-off across multi-factory banking ($25k), threshold jump, and dated relief.
            auto sameOrders = [](const std::vector<ProductionBuildOrder> & a,
                                 const std::vector<ProductionBuildOrder> & b) {
                if (a.size() != b.size())
                    return false;
                for (std::size_t i = 0; i < a.size(); ++i)
                {
                    if (a[i].tile != b[i].tile || a[i].templateIndex != b[i].templateIndex ||
                        a[i].cost != b[i].cost || a[i].utility != b[i].utility ||
                        a[i].ferryBoarding != b[i].ferryBoarding)
                    {
                        return false;
                    }
                }
                return true;
            };
            {
                static constexpr int W = 12, H = 6, HORIZON_C = 6, TANK_AMMO = 9;
                static constexpr double INF_VS_INF = 55.0, INF_VS_TANK = 5.0, TANK_VS_INF = 75.0, TANK_VS_TANK = 55.0;
                static constexpr double HT_VS_INF = 95.0, HT_VS_TANK = 85.0, HT_VS_HT = 55.0;
                static constexpr MilliFunds FUNDS_BANK = 25'000'000, INC_BANK = 5'000'000;
                static constexpr std::int64_t EXACT_WORK = 200'000'000;

                auto makeCombatTmpl = [&](const QString & id, MilliFunds cost, int mp,
                                          std::vector<double> vsAll, std::vector<double> retDmg) {
                    ProductionUnitTemplate t = makeAvTmpl(id, cost, mp, 1, 1, TANK_AMMO, true, false, vsAll);
                    t.gridId = 0;
                    t.baseDamageVsEnemy = {vsAll[1]};
                    t.returnDamageFromEnemy = retDmg;
                    t.enemyFirstStrikeVsMe = retDmg;
                    t.counterDamageWhenStruck = vsAll;
                    return t;
                };
                ProductionModelInput inp;
                inp.planWorkBudget = EXACT_WORK;
                inp.width = W; inp.height = H; inp.horizonTurns = HORIZON_C;
                inp.currentFunds = FUNDS_BANK; inp.nextTurnIncome = INC_BANK;
                inp.grids.push_back(makeGrid(W, H, [](int, int) { return 1; }));
                inp.templates = {
                    makeCombatTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF,
                                   {INF_VS_INF, INF_VS_TANK, INF_VS_TANK}, {TANK_VS_INF}),
                    makeCombatTmpl(QStringLiteral("LIGHT_TANK"), COST_TANK, MP_TANK,
                                   {TANK_VS_INF, TANK_VS_TANK, INF_VS_TANK}, {TANK_VS_TANK}),
                    makeCombatTmpl(QStringLiteral("HEAVY_TANK"), COST_HTANK, MP_HTANK,
                                   {HT_VS_INF, HT_VS_TANK, HT_VS_HT}, {TANK_VS_TANK}),
                };
                inp.templates[0].canCapture = true; inp.templates[0].captureRate = CAP_FULL;
                inp.enemies.push_back({.knowledgeUnitIndex = 10, .tile = {9, 2}, .gridId = 0,
                                       .replacementCost = COST_TANK, .hp = static_cast<double>(UNIT_HP_STEPS),
                                       .movementPoints = MP_TANK, .minRange = 1, .maxRange = 1, .canMoveAndFire = true});
                const std::vector<TilePoint> ownSiteTiles{{1, 1}, {1, 4}, {2, 2}, {2, 4}};
                for (const TilePoint st : ownSiteTiles)
                {
                    inp.sites.push_back({.tile = st, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"),
                                         .buildableTemplateIndices = {0, 1, 2}});
                }
                inp.properties.push_back({.tile = {5, 2}, .income = INC_CITY, .owner = OwnerSign::Neutral});
                inp.properties.push_back({.tile = {6, 4}, .income = INC_CITY, .owner = OwnerSign::Neutral});

                ProductionModelInput inpOff = inp;
                inpOff.disableSearchBounds = true;
                const UnifiedProductionModel mdlOn(inp);
                const UnifiedProductionModel mdlOff(inpOff);
                std::int64_t workOn = EXACT_WORK, workOff = EXACT_WORK;
                const ProductionPlan pOn = mdlOn.planBuilds(ownSiteTiles, FUNDS_BANK, {}, &workOn);
                const ProductionPlan pOff = mdlOff.planBuilds(ownSiteTiles, FUNDS_BANK, {}, &workOff);
                const bool exactMatch = !pOn.budgetExhausted && !pOff.budgetExhausted &&
                    pOn.totalValue == pOff.totalValue && pOn.spentFunds == pOff.spentFunds &&
                    pOn.todayUtility == pOff.todayUtility && pOn.tomorrowUtility == pOff.tomorrowUtility &&
                    sameOrders(pOn.orders, pOff.orders);
                expect(exactMatch,
                       "v5.14(c): multi-factory $25k banking/threshold/relief production bound-on == bound-off");

                // Wave-2 carry + marginalOpenSitesValue bound-on == bound-off and RCVF monotonicity.
                ProductionModelInput nextOn = inp;
                ProductionModelInput nextOff = inpOff;
                const bool carriedOn = mdlOn.carryPurchasesForward(nextOn, pOn, true);
                const bool carriedOff = mdlOff.carryPurchasesForward(nextOff, pOff, true);
                const ProductionPlan p2On = UnifiedProductionModel(nextOn).planBuilds(ownSiteTiles, nextOn.currentFunds);
                const ProductionPlan p2Off = UnifiedProductionModel(nextOff).planBuilds(ownSiteTiles, nextOff.currentFunds);
                const MilliFunds margOn = mdlOn.marginalOpenSitesValue(ownSiteTiles, FUNDS_BANK);
                const MilliFunds margOff = mdlOff.marginalOpenSitesValue(ownSiteTiles, FUNDS_BANK);
                expect(carriedOn == carriedOff && p2On.totalValue == p2Off.totalValue &&
                       sameOrders(p2On.orders, p2Off.orders) && margOn == margOff && margOn >= 0,
                       "v5.14(c): wave-2 carryover and marginalOpenSitesValue bound-on == bound-off");
            }

            // 2. Ferry unlock production bound-on == bound-off.
            {
                static constexpr int W = 12, H = 4, HORIZON_F = 5, SEA_COL = 4;
                static constexpr double INF_VS_INF = 55.0;
                static constexpr MilliFunds FUNDS_FERRY = 10'000'000, INC_FERRY = 5'000'000;
                static constexpr std::int64_t EXACT_WORK = 200'000'000;
                ProductionModelInput inp;
                inp.planWorkBudget = EXACT_WORK;
                inp.width = W; inp.height = H; inp.horizonTurns = HORIZON_F;
                inp.currentFunds = FUNDS_FERRY; inp.nextTurnIncome = INC_FERRY;
                inp.grids = {
                    makeGrid(W, H, [](int x, int) { return x == SEA_COL ? IMPASSABLE_COST : 1; }),
                    makeGrid(W, H, [](int x, int) { return (x == SEA_COL || x == SEA_COL - 1 || x == SEA_COL + 1) ? 1 : IMPASSABLE_COST; }),
                };
                ProductionUnitTemplate infT = makeAvTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF, 1, 1, -1, true, true, {INF_VS_INF, 0.0});
                infT.gridId = 0;
                ProductionUnitTemplate boatT = makeAvTmpl(QStringLiteral("BLACK_BOAT"), COST_BOAT, MP_BOAT, 0, 0, -1, false, false, {0.0, 0.0});
                boatT.gridId = 1; boatT.isTransporter = true; boatT.loadingPlace = 1;
                boatT.unitType = static_cast<std::int32_t>(GameEnums::UnitType_Naval);
                boatT.transportableTemplateIndices = {0}; boatT.hasExplicitTransportList = true;
                inp.templates = {infT, boatT};
                inp.friendlyPassengers.push_back({.tile = {SEA_COL - 2, 1}, .gridId = 0, .movementPoints = MP_INF,
                                                 .canCapture = true, .captureRate = CAP_FULL, .templateIndex = 0});
                inp.sites = {
                    {.tile = {0, 1}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}},
                    {.tile = {SEA_COL - 1, 1}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("HARBOUR"), .buildableTemplateIndices = {1}},
                };
                inp.properties.push_back({.tile = {SEA_COL + 2, 1}, .income = INC_CITY, .owner = OwnerSign::Neutral});
                ProductionModelInput inpOff = inp;
                inpOff.disableSearchBounds = true;
                const std::vector<TilePoint> sites{{0, 1}, {SEA_COL - 1, 1}};
                const ProductionPlan pOn = UnifiedProductionModel(inp).planBuilds(sites, FUNDS_FERRY);
                const ProductionPlan pOff = UnifiedProductionModel(inpOff).planBuilds(sites, FUNDS_FERRY);
                expect(pOn.totalValue == pOff.totalValue && sameOrders(pOn.orders, pOff.orders),
                       "v5.14(c): ferry unlock production bound-on == bound-off");
            }

            // 3. Tactical dirty factor-neighborhood coordinate descent == full-sweep parity on 2-front board.
            {
                static constexpr int W = 22, H = 5, EAST_OFF = 16, DMG_TANK = 55, DMG_ARTY = 70;
                static constexpr qint32 ID_W1 = 7901, ID_W2 = 7902, ID_E1 = 7903, ID_E2 = 7904, ID_EW = 7905, ID_EE = 7906;
                static constexpr std::uint64_t SESS = 7900;
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W; loc->height = H;
                loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                static constexpr int IDX_EW = 4, IDX_EE = 5;
                static constexpr std::int64_t DIRTY_WORK = 100'000'000;
                auto pW2 = makePawn(ID_W2, {1, 1}, MP_INF, COST_INF, false, false, 0, 0);
                pW2.capper = true;
                loc->units = {
                    makePawn(ID_W1, {1, 2}, MP_TANK, COST_TANK, false, false, 0, 0),
                    pW2,
                    makePawn(ID_E1, {EAST_OFF, 2}, MP_TANK, COST_TANK, false, false, 0, 0),
                    makePawn(ID_E2, {EAST_OFF - 1, 2}, MP_ARTY, COST_ARTY, false, false, 0, 0),
                    makePawn(ID_EW, {4, 2}, MP_TANK, COST_TANK, true, false, 0, 0),
                    makePawn(ID_EE, {EAST_OFF + 3, 2}, MP_TANK, COST_TANK, true, false, 0, 0),
                };
                loc->weapon = [](int a, int d, int dist) {
                    if (dist == 1 && (a == 0 || a == 2 || a == IDX_EW || a == IDX_EE) && d != a)
                        return static_cast<double>(DMG_TANK);
                    if (a == IDX_3 && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R && d == IDX_EE)
                        return static_cast<double>(DMG_ARTY);
                    return 0.0;
                };
                loc->ownFire = [](int a, TilePoint, int d, double, double, std::array<int, 2>) -> OwnFireReport {
                    if ((a == 0 && d == IDX_EW) || (a == 2 && d == IDX_EE))
                        return {.damage = static_cast<double>(DMG_TANK), .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                    if (a == IDX_3 && d == IDX_EE)
                        return {.damage = static_cast<double>(DMG_ARTY), .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                    return {};
                };
                auto kW2 = makeKnown({1, 1}, 0, MP_INF, 1, 1, true, true, false);
                kW2.canCapture = true; kW2.captureRate = CAP_FULL;
                auto kE2 = makeKnown({EAST_OFF - 1, 2}, 0, MP_ARTY, ARTY_MIN_R, ARTY_MAX_R, true, false, false);
                const auto know = BattlefieldKnowledge::forTest(W, H, {
                    makeKnown({1, 2}, 0, MP_TANK, 1, 1, true, true, false),
                    kW2,
                    makeKnown({EAST_OFF, 2}, 0, MP_TANK, 1, 1, true, true, false),
                    kE2,
                    makeKnown({4, 2}, 1, MP_TANK, 1, 1, true, true, false),
                    makeKnown({EAST_OFF + 3, 2}, 1, MP_TANK, 1, 1, true, true, false),
                });
                const std::vector<PropertyFacts> props{
                    makeProp(2, 1, -1, false, ObjectiveKind::None),
                    makeProp(EAST_OFF + 1, 1, -1, false, ObjectiveKind::None),
                };
                auto makeFireCand = [&](int uIdx, TilePoint orig, TilePoint dst, MilliFunds uCost,
                                        std::int32_t tgtKi, TilePoint tgtTile, MilliFunds tgtCost, int dmgPct) {
                    CandidateBundle cb = makePosCand(uIdx, orig, dst, uCost);
                    cb.bundle.components.push_back(fireComponent(FireFacts{
                        .targetUnitId = tgtKi, .targetTile = tgtTile, .targetReplacementCost = tgtCost,
                        .targetHpSteps = UNIT_HP_STEPS, .damageSteps = dmgPct / UNIT_HP_STEPS, .counterSteps = 0,
                        .targetRealHp = static_cast<double>(UNIT_HP_STEPS),
                        .isolated = {.damage = static_cast<double>(dmgPct), .counter = 0.0, .weapon = 0, .counterWeapon = -1},
                    }));
                    return cb;
                };
                auto cW2Cap = makePosCand(1, {1, 1}, {2, 1}, COST_INF);
                cW2Cap.bundle.components.push_back(captureComponent({
                    .income = {INC_CITY, INC_CITY}, .ownerBefore = OwnerSign::Neutral, .ownerAfter = OwnerSign::Ours, .turnsUntilOwned = 1}));
                const auto built = buildProb(SESS,
                    {{ID_W1, {1, 2}}, {ID_W2, {1, 1}}, {ID_E1, {EAST_OFF, 2}}, {ID_E2, {EAST_OFF - 1, 2}},
                     {ID_EW, {4, 2}}, {ID_EE, {EAST_OFF + 3, 2}}},
                    {
                        {0, ID_W1, {makePosCand(0, {1, 2}, {1, 2}, COST_TANK), makePosCand(0, {1, 2}, {2, 2}, COST_TANK),
                                    makeFireCand(0, {1, 2}, {3, 2}, COST_TANK, IDX_EW, {4, 2}, COST_TANK, DMG_TANK)}},
                        {1, ID_W2, {makePosCand(1, {1, 1}, {1, 1}, COST_INF), cW2Cap}},
                        {2, ID_E1, {makePosCand(2, {EAST_OFF, 2}, {EAST_OFF, 2}, COST_TANK), makePosCand(2, {EAST_OFF, 2}, {EAST_OFF + 1, 2}, COST_TANK),
                                    makeFireCand(2, {EAST_OFF, 2}, {EAST_OFF + 2, 2}, COST_TANK, IDX_EE, {EAST_OFF + 3, 2}, COST_TANK, DMG_TANK)}},
                        {IDX_3, ID_E2, {makePosCand(IDX_3, {EAST_OFF - 1, 2}, {EAST_OFF - 1, 2}, COST_ARTY),
                                        makeFireCand(IDX_3, {EAST_OFF - 1, 2}, {EAST_OFF + 1, 2}, COST_ARTY, IDX_EE, {EAST_OFF + 3, 2}, COST_TANK, DMG_ARTY)}},
                    },
                    {NO_STOCK_ROW, NO_STOCK_ROW, NO_STOCK_ROW, NO_STOCK_ROW});
                const std::vector<int> start{0, 0, 0, 0};
                const std::vector<int> proposed{0, 0, 0, 0};
                std::int64_t workOn = DIRTY_WORK, workOff = DIRTY_WORK;
                loc->workLeft = &workOn;
                const ReplyBoard boardOn = mkBoard(W, H, loc);
                const auto resOn = optimizeUnifiedTeam(*built.problem, know, makeEmptyField(W), props, *loc,
                    boardOn, start, proposed, 1, workOn, neutralHqFn(), zeroSlotsFn(), nullptr, nullptr, {}, false);
                loc->workLeft = &workOff;
                const auto resOff = optimizeUnifiedTeam(*built.problem, know, makeEmptyField(W), props, *loc,
                    boardOn, start, proposed, 1, workOff, neutralHqFn(), zeroSlotsFn(), nullptr, nullptr, {}, true);
                expect(resOn.bestScore.valid && resOff.bestScore.valid &&
                       resOn.bestScore.rankingKey() == resOff.bestScore.rankingKey() &&
                       resOn.bestTeam == resOff.bestTeam &&
                       resOn.evals <= resOff.evals,
                       "v5.14(c): 2-front tactical dirty-on == full-sweep parity with fewer/equal evals");
            }

            // 4. Reviewer #1230 & #1231 counterexample fixtures: discrete ord gap & multi-wave $7k/$16k threshold.
            {
                static constexpr int W = 10, H_MAP = 4, HORIZON_5 = 5, HORIZON_8 = 8;
                static constexpr MilliFunds INC_9K = 9'000'000, INC_7K = 7'000'000;
                static constexpr MilliFunds FUNDS_5K = 5'000'000, FUNDS_14K = 14'000'000, FUNDS_45K = 45'000'000;
                static constexpr MilliFunds COST_7K = 7'000'000, COST_1K = 1'000'000, COST_16K = 16'000'000;
                static constexpr std::int64_t EXACT_WORK = 200'000'000;
                auto makeFixtureTmpl = [&](const QString & name, MilliFunds cost, int mp,
                                           std::vector<double> vsAll, std::vector<double> retDmg) {
                    ProductionUnitTemplate t = makeAvTmpl(name, cost, mp, 1, 1, -1, true, false, vsAll);
                    t.gridId = 0;
                    t.baseDamageVsEnemy = {vsAll[0]};
                    t.returnDamageFromEnemy = retDmg;
                    t.enemyFirstStrikeVsMe = retDmg;
                    t.counterDamageWhenStruck = {vsAll[0]};
                    return t;
                };
                // Fixture A (#1230): 2 factories, minOrdW = 9k, $7k Tank vs $1k Inf.
                {
                    static constexpr double DMG_TANK_VS_E = 70.0, DMG_INF_VS_E = 10.0, RET_DMG = 10.0;
                    ProductionModelInput inp;
                    inp.planWorkBudget = EXACT_WORK;
                    inp.width = W; inp.height = H_MAP; inp.horizonTurns = HORIZON_5;
                    inp.currentFunds = FUNDS_5K; inp.nextTurnIncome = INC_9K;
                    inp.grids.push_back(makeGrid(W, H_MAP, [](int, int) { return 1; }));
                    inp.templates = {
                        makeFixtureTmpl(QStringLiteral("INF_1K"), COST_1K, MP_INF, {DMG_INF_VS_E}, {RET_DMG}),
                        makeFixtureTmpl(QStringLiteral("TANK_7K"), COST_7K, MP_TANK, {DMG_TANK_VS_E}, {RET_DMG}),
                    };
                    inp.templates[0].canCapture = true; inp.templates[0].captureRate = CAP_FULL;
                    inp.enemies.push_back({.knowledgeUnitIndex = 10, .tile = {7, 1}, .gridId = 0,
                                           .replacementCost = COST_16K, .hp = static_cast<double>(UNIT_HP_STEPS),
                                           .movementPoints = MP_TANK, .minRange = 1, .maxRange = 1, .canMoveAndFire = true});
                    const std::vector<TilePoint> ownSites{{1, 1}, {1, 2}};
                    for (const TilePoint st : ownSites)
                        inp.sites.push_back({.tile = st, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1}});
                    inp.properties.push_back({.tile = {5, 1}, .income = COST_1K, .owner = OwnerSign::Neutral});
                    for (const MilliFunds bank : {FUNDS_5K, INC_9K, FUNDS_14K})
                    {
                        inp.currentFunds = bank;
                        ProductionModelInput inpOff = inp;
                        inpOff.disableSearchBounds = true;
                        const ProductionPlan pOn = UnifiedProductionModel(inp).planBuilds(ownSites, bank);
                        const ProductionPlan pOff = UnifiedProductionModel(inpOff).planBuilds(ownSites, bank);
                        expect(!pOn.budgetExhausted && !pOff.budgetExhausted &&
                               pOn.totalValue == pOff.totalValue && sameOrders(pOn.orders, pOff.orders),
                               "v5.14(c): #1230 minOrd=9k / 7k Tank / 1k Inf discrete gap bound-on == bound-off");
                    }
                }
                // Fixture B (#1231): H = 8 (5 carry waves), 1 factory, minOrdW = 7k, $7k Tank vs $16k MdTank, $45k bank.
                {
                    static constexpr double DMG_TANK_LOW = 10.0, DMG_MD_HIGH = 95.0, RET_ZERO = 0.0;
                    ProductionModelInput inp;
                    inp.planWorkBudget = EXACT_WORK;
                    inp.width = W; inp.height = H_MAP; inp.horizonTurns = HORIZON_8;
                    inp.currentFunds = FUNDS_45K; inp.nextTurnIncome = INC_7K;
                    inp.grids.push_back(makeGrid(W, H_MAP, [](int, int) { return 1; }));
                    inp.templates = {
                        makeFixtureTmpl(QStringLiteral("TANK_7K"), COST_7K, MP_TANK, {DMG_TANK_LOW}, {RET_ZERO}),
                        makeFixtureTmpl(QStringLiteral("MDTANK_16K"), COST_16K, MP_TANK, {DMG_MD_HIGH}, {RET_ZERO}),
                    };
                    inp.enemies.push_back({.knowledgeUnitIndex = 10, .tile = {7, 1}, .gridId = 0,
                                           .replacementCost = COST_16K, .hp = static_cast<double>(UNIT_HP_STEPS),
                                           .movementPoints = MP_TANK, .minRange = 1, .maxRange = 1, .canMoveAndFire = true});
                    const std::vector<TilePoint> ownSites{{1, 1}};
                    inp.sites.push_back({.tile = {1, 1}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1}});
                    for (const MilliFunds bank : {INC_7K, COST_16K, FUNDS_45K})
                    {
                        inp.currentFunds = bank;
                        ProductionModelInput inpOff = inp;
                        inpOff.disableSearchBounds = true;
                        const ProductionPlan pOn = UnifiedProductionModel(inp).planBuilds(ownSites, bank);
                        const ProductionPlan pOff = UnifiedProductionModel(inpOff).planBuilds(ownSites, bank);
                        expect(!pOn.budgetExhausted && !pOff.budgetExhausted &&
                               pOn.totalValue == pOff.totalValue && sameOrders(pOn.orders, pOff.orders),
                               "v5.14(c): #1231 H=8 1-factory minOrd=7k $7k/$16k threshold bound-on == bound-off");
                    }
                }
                // Fixture C (#1277): 2 factories, H=5, minOrd=12k, $6k depleting unit vs $6.5k high-W2 unit across banks.
                {
                    static constexpr MilliFunds INC_12K = 12'000'000, COST_6K = 6'000'000, COST_6500 = 6'500'000;
                    static constexpr MilliFunds BANK_1K = 1'000'000, BANK_13K = 13'000'000;
                    static constexpr double DMG_A = 65.0, DMG_B = 90.0, RET_ZERO = 0.0;
                    ProductionModelInput inp;
                    inp.planWorkBudget = EXACT_WORK;
                    inp.width = W; inp.height = H_MAP; inp.horizonTurns = HORIZON_5;
                    inp.nextTurnIncome = INC_12K;
                    inp.grids.push_back(makeGrid(W, H_MAP, [](int, int) { return 1; }));
                    ProductionUnitTemplate unitA = makeAvTmpl(QStringLiteral("ART_6K"), COST_6K, MP_TANK, 2, 3, -1, false, false, {DMG_A, DMG_A});
                    unitA.gridId = 0; unitA.baseDamageVsEnemy = {DMG_A, DMG_A};
                    unitA.returnDamageFromEnemy = {RET_ZERO, RET_ZERO}; unitA.enemyFirstStrikeVsMe = {RET_ZERO, RET_ZERO};
                    unitA.counterDamageWhenStruck = {RET_ZERO, RET_ZERO};
                    ProductionUnitTemplate unitB = makeAvTmpl(QStringLiteral("TANK_6500"), COST_6500, MP_INF, 1, 1, -1, true, false, {DMG_B, DMG_B});
                    unitB.gridId = 0; unitB.baseDamageVsEnemy = {DMG_B, DMG_B};
                    unitB.returnDamageFromEnemy = {RET_ZERO, RET_ZERO}; unitB.enemyFirstStrikeVsMe = {RET_ZERO, RET_ZERO};
                    unitB.counterDamageWhenStruck = {DMG_B, DMG_B};
                    inp.templates = {unitA, unitB};
                    inp.enemies.push_back({.knowledgeUnitIndex = 10, .tile = {4, 1}, .gridId = 0,
                                           .replacementCost = COST_16K, .hp = static_cast<double>(UNIT_HP_STEPS),
                                           .movementPoints = MP_INF, .minRange = 1, .maxRange = 1, .canMoveAndFire = true});
                    inp.enemies.push_back({.knowledgeUnitIndex = 11, .tile = {4, 2}, .gridId = 0,
                                           .replacementCost = COST_16K, .hp = static_cast<double>(UNIT_HP_STEPS),
                                           .movementPoints = MP_INF, .minRange = 1, .maxRange = 1, .canMoveAndFire = true});
                    const std::vector<TilePoint> ownSites{{1, 1}, {1, 2}};
                    for (const TilePoint st : ownSites)
                        inp.sites.push_back({.tile = st, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1}});
                    for (const MilliFunds bank : {BANK_1K, COST_7K, BANK_13K})
                    {
                        inp.currentFunds = bank;
                        ProductionModelInput inpOff = inp;
                        inpOff.disableSearchBounds = true;
                        const ProductionPlan pOn = UnifiedProductionModel(inp).planBuilds(ownSites, bank);
                        const ProductionPlan pOff = UnifiedProductionModel(inpOff).planBuilds(ownSites, bank);
                        expect(!pOn.budgetExhausted && !pOff.budgetExhausted &&
                               pOn.totalValue == pOff.totalValue && sameOrders(pOn.orders, pOff.orders),
                               "v5.14(c): #1277 H=5 2-factory cross-wave depletion bound-on == bound-off");
                    }
                }
                // Fixture D (#1277 Blocker 3): indirect-zoned slow-walk property must not collide in carryoverLpCache.
                {
                    static constexpr int W_ZONE = 12, HORIZON_7 = 7;
                    static constexpr double DMG_ART = 60.0, RET_ZERO = 0.0;
                    ProductionModelInput inp;
                    inp.planWorkBudget = EXACT_WORK;
                    inp.width = W_ZONE; inp.height = H_MAP; inp.horizonTurns = HORIZON_7;
                    inp.nextTurnIncome = COST_7K;
                    inp.grids.push_back(makeGrid(W_ZONE, H_MAP, [](int, int) { return 1; }));
                    ProductionUnitTemplate infT = makeFixtureTmpl(QStringLiteral("INF_1K"), COST_1K, 1, {0.0}, {RET_ZERO});
                    infT.canCapture = true; infT.captureRate = CAP_FULL;
                    ProductionUnitTemplate artT = makeAvTmpl(QStringLiteral("ROCKET_6K"), COST_7K, MP_TANK, 2, 5, -1, false, false, {DMG_ART});
                    artT.gridId = 0; artT.baseDamageVsEnemy = {DMG_ART};
                    artT.returnDamageFromEnemy = {RET_ZERO}; artT.enemyFirstStrikeVsMe = {RET_ZERO};
                    artT.counterDamageWhenStruck = {RET_ZERO};
                    inp.templates = {infT, artT};
                    inp.properties.push_back({.tile = {8, 1}, .income = COST_1K, .owner = OwnerSign::Neutral, .claimedTurn = HORIZON_7});
                    inp.properties.push_back({.tile = {2, 1}, .income = COST_1K, .owner = OwnerSign::Neutral, .claimedTurn = HORIZON_7});
                    const std::vector<TilePoint> ownSites{{1, 1}, {1, 2}};
                    for (const TilePoint st : ownSites)
                        inp.sites.push_back({.tile = st, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1}});
                    inp.currentFunds = FUNDS_14K;
                    ProductionModelInput inpOff = inp;
                    inpOff.disableSearchBounds = true;
                    const ProductionPlan pOn = UnifiedProductionModel(inp).planBuilds(ownSites, FUNDS_14K);
                    const ProductionPlan pOff = UnifiedProductionModel(inpOff).planBuilds(ownSites, FUNDS_14K);
                    expect(!pOn.budgetExhausted && !pOff.budgetExhausted &&
                           pOn.totalValue == pOff.totalValue && sameOrders(pOn.orders, pOff.orders),
                           "v5.14(c): #1277 indirect-zoned slow-walk property cache bound-on == bound-off");
                }
                // Fixture E (#1283): 5-factory H=4 F0 Tank unlocking hasDirectArmor for F1..F4 Inf replay jump.
                {
                    static constexpr int W_REP = 10, H_REP = 6, HORIZON_4 = 4, N_FAC = 5;
                    static constexpr MilliFunds INC_10K = 10'000'000, BANK_1K = 1'000'000;
                    static constexpr double DMG_TANK = 50.0, DMG_INF = 5.0, RET_LOW = 5.0;
                    ProductionModelInput inp;
                    inp.planWorkBudget = EXACT_WORK;
                    inp.width = W_REP; inp.height = H_REP; inp.horizonTurns = HORIZON_4;
                    inp.nextTurnIncome = INC_10K;
                    inp.grids.push_back(makeGrid(W_REP, H_REP, [](int, int) { return 1; }));
                    ProductionUnitTemplate infT = makeFixtureTmpl(QStringLiteral("INF_1K"), COST_1K, MP_INF, {DMG_INF}, {RET_LOW});
                    infT.canCapture = true; infT.captureRate = CAP_FULL;
                    ProductionUnitTemplate tankT = makeFixtureTmpl(QStringLiteral("TANK_7K"), COST_7K, MP_TANK, {DMG_TANK}, {RET_LOW});
                    inp.templates = {infT, tankT};
                    inp.enemies.push_back({.knowledgeUnitIndex = 10, .tile = {7, 2}, .gridId = 0,
                                           .replacementCost = COST_7K, .hp = static_cast<double>(UNIT_HP_STEPS),
                                           .movementPoints = MP_TANK, .minRange = 1, .maxRange = 1, .canMoveAndFire = true});
                    std::vector<TilePoint> ownSites;
                    for (int s = 0; s < N_FAC; ++s)
                    {
                        ownSites.push_back({1, s});
                        inp.sites.push_back({.tile = {1, s}, .owner = OwnerSign::Ours,
                                             .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1}});
                        if (s > 0)
                        {
                            inp.properties.push_back({.tile = {3, s}, .income = COST_1K, .owner = OwnerSign::Neutral});
                            inp.properties.push_back({.tile = {5, s}, .income = COST_7K, .owner = OwnerSign::Neutral});
                        }
                    }
                    for (const MilliFunds bank : {BANK_1K, COST_7K})
                    {
                        inp.currentFunds = bank;
                        ProductionModelInput inpOff = inp;
                        inpOff.disableSearchBounds = true;
                        const ProductionPlan pOn = UnifiedProductionModel(inp).planBuilds(ownSites, bank);
                        const ProductionPlan pOff = UnifiedProductionModel(inpOff).planBuilds(ownSites, bank);
                        expect(!pOn.budgetExhausted && !pOff.budgetExhausted &&
                               pOn.totalValue == pOff.totalValue && sameOrders(pOn.orders, pOff.orders),
                               "v5.14(c): #1283 5-factory H=4 Tank+4Inf hasDirectArmor replay jump bound-on == bound-off");
                    }
                }
            }
        }

        // v5.14(d): Turn-0 capture completion on a 10/20 Factory or City must strictly dominate abandoning/relaying it.
        void testV514Commit5DCaptureCompletionDominance(ExpectFn expect)
        {
            static constexpr int W = 8, H = 4, TGT_X = 2, FAC2_X = 4, INF2_X = 1, STEP_X = 3;
            static constexpr qint32 ID_C1 = 8101, ID_C2 = 8102;
            static constexpr std::uint64_t SESS_FAC = 8100, SESS_CITY = 8110;
            static constexpr MilliFunds NEXT_INC = 10'000'000;
            static constexpr double TANK_VS_INF = 75.0;
            auto runScenario = [&](bool targetIsFactory, std::uint64_t sess) {
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W; loc->height = H;
                loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                auto p1 = makePawn(ID_C1, {TGT_X, 0}, MP_INF, COST_INF, false, false, 0, 0);
                p1.capper = true;
                auto p2 = makePawn(ID_C2, {INF2_X, 0}, MP_INF, COST_INF, false, false, 0, 0);
                p2.capper = true;
                loc->units = {p1, p2};
                KnownUnit k1 = makeKnown({TGT_X, 0}, 0, MP_INF, 1, 1, true, true, false);
                k1.canCapture = true; k1.captureRate = CAP_FULL; k1.capturePoints = CAP_FULL;
                KnownUnit k2 = makeKnown({INF2_X, 0}, 0, MP_INF, 1, 1, true, true, false);
                k2.canCapture = true; k2.captureRate = CAP_FULL;
                const auto know = BattlefieldKnowledge::forTest(W, H, {k1, k2});
                PropertyFacts tgtProp = targetIsFactory
                    ? makeProp(TGT_X, 0, NO_OWNER, true, ObjectiveKind::None, "LIGHT_TANK")
                    : makeProp(TGT_X, 0, NO_OWNER);
                tgtProp.capturerIndex = 0; tgtProp.capturePoints = CAP_FULL;
                tgtProp.captureRate = CAP_FULL; tgtProp.captureTurnsRemaining = 1;
                PropertyFacts fac2 = makeProp(FAC2_X, 0, NO_OWNER, true, ObjectiveKind::None, "LIGHT_TANK");
                const std::vector<PropertyFacts> props{tgtProp, fac2};
                const auto field = PropertyStockDiagnosticFixture::line({
                    .width = W, .horizon = HORIZON_STD, .points = CAP_POINTS, .rate = CAP_FULL,
                    .movementPoints = MP_INF, .rowX = TGT_X, .carried = CAP_FULL,
                    .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                    .columns = {{.x = TGT_X, .income = INC_CITY, .owner = OwnerSign::Neutral},
                                {.x = FAC2_X, .income = INC_CITY, .owner = OwnerSign::Neutral}}});
                ProductionModelInput prodIn;
                prodIn.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                prodIn.horizonTurns = HORIZON_STD; prodIn.width = W; prodIn.height = H;
                prodIn.nextTurnIncome = NEXT_INC; prodIn.grids = loc->grids;
                prodIn.templates = {makeAvTmpl(QStringLiteral("LIGHT_TANK"), COST_TANK, MP_TANK, 1, 1, -1, true, false, {TANK_VS_INF})};
                prodIn.enemies = {{.tile = {W - 1, H - 1}, .gridId = 0, .replacementCost = COST_INF,
                    .hp = static_cast<double>(UNIT_HP_STEPS), .movementPoints = MP_INF,
                    .minRange = 1, .maxRange = 1, .canMoveAndFire = true}};
                prodIn.sites = {{.tile = {FAC2_X, 0}, .owner = OwnerSign::Neutral, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}}};
                if (targetIsFactory)
                    prodIn.sites.push_back({.tile = {TGT_X, 0}, .owner = OwnerSign::Neutral, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}});
                UnifiedProductionModel prodModel(std::move(prodIn));

                CandidateBundle cFinish = makePosCand(0, {TGT_X, 0}, {TGT_X, 0}, COST_INF);
                cFinish.bundle.components.push_back(captureComponent({
                    .income = {INC_CITY, INC_CITY}, .ownerBefore = OwnerSign::Neutral, .ownerAfter = OwnerSign::Ours, .turnsUntilOwned = 0}));
                CandidateBundle cAbandon = makePosCand(0, {TGT_X, 0}, {STEP_X, 0}, COST_INF);
                CandidateBundle cWait2 = makePosCand(1, {INF2_X, 0}, {INF2_X, 0}, COST_INF);
                CandidateBundle cRelay2 = makePosCand(1, {INF2_X, 0}, {TGT_X, 0}, COST_INF);
                cRelay2.bundle.components.push_back(captureComponent({
                    .income = {INC_CITY, INC_CITY}, .ownerBefore = OwnerSign::Neutral, .ownerAfter = OwnerSign::Ours, .turnsUntilOwned = 1}));
                const auto built = buildProb(sess, {{ID_C1, {TGT_X, 0}}, {ID_C2, {INF2_X, 0}}},
                    {{0, ID_C1, {cFinish, cAbandon}}, {1, ID_C2, {cWait2, cRelay2}}}, {0, NO_STOCK_ROW});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, know, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn(), &prodModel);
                const std::array<int, 2> chFinish{0, 0}, chAbandon{1, 1};
                return std::pair{ev.evaluate(chFinish), ev.evaluate(chAbandon)};
            };
            const auto [facFin, facAb] = runScenario(true, SESS_FAC);
            expect(facFin.valid && facAb.valid && facFin.worstEconomicValue > facAb.worstEconomicValue,
                   "v5.14(d): finishing 10/20 neutral Factory capture today strictly dominates abandoning/relaying it");
            const auto [cityFin, cityAb] = runScenario(false, SESS_CITY);
            expect(cityFin.valid && cityAb.valid && cityFin.worstEconomicValue > cityAb.worstEconomicValue,
                   "v5.14(d): finishing 10/20 neutral City capture today strictly dominates abandoning it for future factory match");
        }

        // v5.14(e): Step A conservation & 1:1 mirror regression coverage (transport guard/interception, mirrored prod claims,
        // Turn-0 contested neutral dominance, and zero ownCapturableProperties double-subtraction).
        void testV514Commit5EConservationAndMirror(ExpectFn expect)
        {
            // 1. Guarded HQ beyond 2 turns (2 guards vs 1 cover) + newly-loaded / unloadTurn>=2 AA interception -> zero runaway transport value.
            {
                static constexpr int W = 18, H = 5, HORIZON_TR = 10;
                static constexpr int MP_TCOPTER = 6, MP_AA = 6;
                static constexpr MilliFunds COST_TCOPTER = 5'000'000, COST_AA = 8'000'000;
                static constexpr qint32 ID_TR = 8201, ID_INF = 8202, ID_COV = 8203, ID_AA1 = 8204, ID_AA2 = 8205;
                static constexpr double AA_VS_AIR = 120.0, AA_VS_INF = 105.0, TANK_VS_AA = 65.0;
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W; loc->height = H;
                loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                auto pTr = makePawn(ID_TR, {1, 2}, MP_TCOPTER, COST_TCOPTER, false, false, 0, 0);
                pTr.hasNativeWeapon = false; pTr.transportCapacity = true; pTr.loadingPlace = 1; pTr.compatiblePassengerKis = {1};
                auto pInf = makePawn(ID_INF, {0, 2}, MP_INF, COST_INF, false, false, 0, 0);
                pInf.capper = true;
                auto pCov = makePawn(ID_COV, {2, 2}, MP_TANK, COST_TANK, false, false, 0, 0);
                // Two enemy AAs guarding enemy HQ at (16, 2) from 3 turns away (outside old GUARD_PROXIMITY_TURNS=2) and at AA reach.
                auto pAa1 = makePawn(ID_AA1, {16, 0}, MP_AA, COST_AA, true, false, 0, 0);
                auto pAa2 = makePawn(ID_AA2, {16, 4}, MP_AA, COST_AA, true, false, 0, 0);
                loc->units = {pTr, pInf, pCov, pAa1, pAa2};
                loc->weapon = [](int a, int d, int dist) {
                    if (dist != 1)
                        return 0.0;
                    if (a == 3 || a == 4)
                        return d == 0 ? AA_VS_AIR : (d == 1 ? AA_VS_INF : 0.0);
                    if (a == 2 && (d == 3 || d == 4))
                        return TANK_VS_AA;
                    return 0.0;
                };
                KnownUnit kTr = makeKnown({1, 2}, 0, MP_TCOPTER, 0, 0, false, false, false);
                KnownUnit kInf = makeKnown({0, 2}, 0, MP_INF, 1, 1, true, true, false);
                kInf.canCapture = true; kInf.captureRate = CAP_FULL;
                KnownUnit kCov = makeKnown({2, 2}, 0, MP_TANK, 1, 1, true, true, false);
                KnownUnit kAa1 = makeKnown({16, 0}, 1, MP_AA, 1, 1, true, true, false);
                KnownUnit kAa2 = makeKnown({16, 4}, 1, MP_AA, 1, 1, true, true, false);
                const auto know = BattlefieldKnowledge::forTest(W, H, {kTr, kInf, kCov, kAa1, kAa2});
                const std::vector<PropertyFacts> props{
                    makeProp(0, 0, 0, false, ObjectiveKind::Headquarters),
                    makeProp(16, 2, 1, false, ObjectiveKind::Headquarters),
                };
                CandidateBundle cTrWait = makePosCand(0, {1, 2}, {1, 2}, COST_TCOPTER);
                CandidateBundle cInfWait = makePosCand(1, {0, 2}, {0, 2}, COST_INF);
                CandidateBundle cInfLoad = makePosCand(1, {0, 2}, {1, 2}, COST_INF);
                ServiceFacts loadSf;
                loadSf.serviceKind = ServiceActionKind::Load;
                loadSf.partnerUnitId = 0;
                loadSf.partnerKnowledgeIndex = 0;
                loadSf.transportSlotsAvailable = 1;
                cInfLoad.bundle.components.push_back(serviceComponent(loadSf));
                CandidateBundle cCovWait = makePosCand(2, {2, 2}, {2, 2}, COST_TANK);
                const auto built = buildProb(8200,
                    {{ID_TR, {1, 2}}, {ID_INF, {0, 2}}, {ID_COV, {2, 2}}, {ID_AA1, {16, 0}}, {ID_AA2, {16, 4}}},
                    {{0, ID_TR, {cTrWait}}, {1, ID_INF, {cInfWait, cInfLoad}}, {2, ID_COV, {cCovWait}}},
                    {NO_STOCK_ROW, NO_STOCK_ROW, NO_STOCK_ROW});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, know, makeEmptyField(W), props, *loc, board, 1, work,
                                        neutralHqFn(), zeroSlotsFn());
                const std::array<int, 3> ch{0, 1, 0};
                const UnifiedTeamScore sc = ev.evaluate(ch);
                expect(sc.valid && sc.transportValue <= 0,
                       "v5.14(e): guarded enemy HQ + AA-intercepted newly-loaded T-Copter drop yields zero runaway transportValue");
            }

            // 2. Mirrored enemy production claims + mp.blocked mirror restore symmetric enemy open-site value.
            {
                static constexpr int W = 12, H = 4, HORIZON_M = 6;
                static constexpr MilliFunds FUNDS_M = 3'000'000, INC_M = 2'000'000;
                ProductionModelInput inp;
                inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                inp.width = W; inp.height = H; inp.horizonTurns = HORIZON_M;
                inp.currentFunds = FUNDS_M; inp.nextTurnIncome = INC_M;
                inp.grids.push_back(makeGrid(W, H, [](int, int) { return 1; }));
                ProductionUnitTemplate infT = makeAvTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF, 1, 1, -1, true, true, {55.0});
                infT.gridId = 0; infT.canCapture = true; infT.captureRate = CAP_FULL;
                inp.templates = {infT};
                inp.sites = {
                    {.tile = {1, 1}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"),
                     .buildableTemplateIndices = {0}, .ownerAvailableFunds = FUNDS_M, .ownerLiquidFunds = FUNDS_M, .ownerIncome = INC_M},
                    {.tile = {10, 1}, .owner = OwnerSign::Enemy, .buildingId = QStringLiteral("FACTORY"),
                     .buildableTemplateIndices = {0}, .ownerAvailableFunds = FUNDS_M, .ownerLiquidFunds = FUNDS_M, .ownerIncome = INC_M},
                };
                // City near our factory is blocked for enemy; city near enemy factory is blocked for us (must NOT stay blocked in enemy mirror).
                inp.properties = {
                    {.tile = {3, 1}, .income = INC_CITY, .owner = OwnerSign::Neutral, .claimedTurn = HORIZON_M,
                     .blocked = false, .enemyCapperTurn = 2, .enemySequentialClaimedTurn = HORIZON_M,
                     .hasEnemySequentialClaimedTurn = true, .enemyBlocked = true, .hasEnemyBlocked = true},
                    {.tile = {8, 1}, .income = INC_CITY, .owner = OwnerSign::Neutral, .claimedTurn = HORIZON_M,
                     .blocked = true, .enemyCapperTurn = 2, .enemySequentialClaimedTurn = HORIZON_M,
                     .hasEnemySequentialClaimedTurn = true, .enemyBlocked = false, .hasEnemyBlocked = true},
                };
                const UnifiedProductionModel mdl(inp);
                const std::array<TilePoint, 1> ownSiteArr{TilePoint{1, 1}};
                const std::array<TilePoint, 1> enemySiteArr{TilePoint{10, 1}};
                const MilliFunds ownOpen = mdl.marginalOpenSitesValue(ownSiteArr, FUNDS_M);
                const MilliFunds enemyOpen = mdl.enemyMarginalOpenSitesValue(enemySiteArr, FUNDS_M);
                expect(ownOpen > 0 && enemyOpen > 0 && ownOpen == enemyOpen,
                       "v5.14(e): mirrored enemy production restores symmetric open-site value with enemyBlocked & conserved claims");
            }

            // 3. Turn-0 contested neutral city capture dominance (no ping-pong) + zero ownCapturableProperties double-subtraction.
            {
                static constexpr int W = 8, H = 3, CITY_A_X = 2, CITY_B_X = 4, ENEMY_X = 5, OWN_CITY_X = 6;
                static constexpr qint32 ID_F1 = 8221, ID_E1 = 8222;
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W; loc->height = H;
                loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                auto pF = makePawn(ID_F1, {CITY_A_X, 0}, MP_INF, COST_INF, false, false, 0, 0);
                pF.capper = true;
                auto pE = makePawn(ID_E1, {ENEMY_X, 0}, MP_INF, COST_INF, true, false, 0, 0);
                pE.capper = true;
                loc->units = {pF, pE};
                KnownUnit kF = makeKnown({CITY_A_X, 0}, 0, MP_INF, 1, 1, true, true, false);
                kF.canCapture = true; kF.captureRate = CAP_FULL; kF.capturePoints = CAP_FULL;
                KnownUnit kE = makeKnown({ENEMY_X, 0}, 1, MP_INF, 1, 1, true, true, false);
                kE.canCapture = true; kE.captureRate = CAP_FULL;
                const auto know = BattlefieldKnowledge::forTest(W, H, {kF, kE});
                PropertyFacts propA = makeProp(CITY_A_X, 0, NO_OWNER);
                propA.capturerIndex = 0; propA.capturePoints = CAP_FULL;
                propA.captureRate = CAP_FULL; propA.captureTurnsRemaining = 1;
                PropertyFacts propB = makeProp(CITY_B_X, 0, NO_OWNER);
                PropertyFacts propOwn = makeProp(OWN_CITY_X, 0, 0);
                const std::vector<PropertyFacts> props{propA, propB, propOwn};
                PropertyStockField field = PropertyStockDiagnosticFixture::line({
                    .width = W, .horizon = HORIZON_STD, .points = CAP_POINTS, .rate = CAP_FULL,
                    .movementPoints = MP_INF, .rowX = CITY_A_X, .carried = CAP_FULL,
                    .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                    .columns = {{.x = CITY_A_X, .income = INC_CITY, .owner = OwnerSign::Neutral},
                                {.x = CITY_B_X, .income = INC_CITY, .owner = OwnerSign::Neutral},
                                {.x = OWN_CITY_X, .income = INC_CITY, .owner = OwnerSign::Ours}}});
                PropertyStockDiagnosticFixture::addEnemyRow(field, 1, ENEMY_X, MP_INF, CAP_FULL);
                CandidateBundle cFinishA = makePosCand(0, {CITY_A_X, 0}, {CITY_A_X, 0}, COST_INF);
                cFinishA.bundle.components.push_back(captureComponent({
                    .income = {INC_CITY, INC_CITY}, .ownerBefore = OwnerSign::Neutral, .ownerAfter = OwnerSign::Ours, .turnsUntilOwned = 0}));
                CandidateBundle cAbandonToB = makePosCand(0, {CITY_A_X, 0}, {CITY_B_X, 0}, COST_INF);
                cAbandonToB.bundle.components.push_back(captureComponent({
                    .income = {INC_CITY, INC_CITY}, .ownerBefore = OwnerSign::Neutral, .ownerAfter = OwnerSign::Ours, .turnsUntilOwned = 1}));
                const auto built = buildProb(8220, {{ID_F1, {CITY_A_X, 0}}}, {{0, ID_F1, {cFinishA, cAbandonToB}}}, {0});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, know, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                const std::array<int, 1> chFinish{0}, chAbandon{1};
                const UnifiedTeamScore sFin = ev.evaluate(chFinish);
                const UnifiedTeamScore sAb = ev.evaluate(chAbandon);
                expect(sFin.valid && sAb.valid && sFin.worstEconomicValue > sAb.worstEconomicValue,
                       "v5.14(e): finishing 10/20 contested neutral city today strictly dominates abandoning it for adjacent contested neutral");
                // Verify OwnerSign::Ours plain income threat is priced strictly once (not double-subtracted).
                const MilliFunds singleEnemyCapBound = 2 * INC_CITY * HORIZON_STD;
                expect(sFin.ownCaptureRisk > 0 && sFin.ownCaptureRisk <= singleEnemyCapBound &&
                       sFin.postReplyStock > -singleEnemyCapBound,
                       "v5.14(e): OwnerSign::Ours plain-income threat is priced strictly once without double-subtraction");
            }
        }

        // v5.14(f): Section 8 latency & admissibility regression coverage (multi-site cross-wave bounds,
        // exact unused-site superset dominance, dirty coupled-escape parity, and 1T == 4T == 8T 1-work cache hits).
        void testV514Commit5FLatencyAndAdmissibility(ExpectFn expect)
        {
            static constexpr MilliFunds COST_INF = 1'000'000;
            static constexpr MilliFunds COST_TANK = 7'000'000;
            static constexpr MilliFunds COST_ARTY = 6'000'000;
            static constexpr MilliFunds INC_CITY = 1'000'000;
            static constexpr std::int32_t MP_INF = 3;
            static constexpr std::int32_t MP_TANK = 6;
            static constexpr std::int32_t MP_ARTY = 5;
            static constexpr std::int32_t HORIZON_LONG = 5;

            // 1. Multi-site (4-factory) H=5 cross-wave cash conservation + trim bound: bound-on == bound-off exact parity.
            {
                static constexpr int W = 12, H = 6;
                static constexpr MilliFunds FUNDS_4F = 10'000'000;
                static constexpr MilliFunds INCOME_4F = 5'000'000;
                ProductionModelInput base;
                base.width = W; base.height = H;
                base.horizonTurns = HORIZON_LONG;
                base.capturePointsToCapture = 20;
                base.currentFunds = FUNDS_4F;
                base.nextTurnIncome = INCOME_4F;
                base.computeEnemySiteSurpluses = false;
                base.computeOwnSiteSurpluses = false;
                base.planWorkBudget = 50'000'000;
                base.grids = {makeGrid(W, H, [](int, int) { return 1; })};

                ProductionUnitTemplate infT;
                infT.unitId = QStringLiteral("INFANTRY");
                infT.cost = COST_INF; infT.movementPoints = MP_INF;
                infT.canCapture = true; infT.captureRate = UNIT_HP_STEPS;
                infT.hasWeapons = true; infT.canMoveAndFire = true; infT.gridId = 0;
                infT.baseDamageVsEnemy = {10.0, 10.0};
                infT.returnDamageFromEnemy = {55.0, 55.0};

                ProductionUnitTemplate tankT;
                tankT.unitId = QStringLiteral("LIGHT_TANK");
                tankT.cost = COST_TANK; tankT.movementPoints = MP_TANK;
                tankT.hasWeapons = true; tankT.canMoveAndFire = true; tankT.gridId = 0;
                tankT.baseDamageVsEnemy = {55.0, 55.0};
                tankT.returnDamageFromEnemy = {30.0, 30.0};

                ProductionUnitTemplate artyT;
                artyT.unitId = QStringLiteral("ARTILLERY");
                artyT.cost = COST_ARTY; artyT.movementPoints = MP_ARTY;
                artyT.minRange = 2; artyT.maxRange = 3;
                artyT.hasWeapons = true; artyT.canMoveAndFire = false; artyT.gridId = 0;
                artyT.baseDamageVsEnemy = {70.0, 70.0};
                artyT.returnDamageFromEnemy = {0.0, 0.0};
                base.templates = {infT, tankT, artyT};

                ProductionEnemyUnit e0;
                e0.knowledgeUnitIndex = 0; e0.tile = {8, 1}; e0.gridId = 0;
                e0.replacementCost = COST_TANK; e0.hp = 10.0; e0.movementPoints = MP_TANK;
                e0.canMoveAndFire = true;
                ProductionEnemyUnit e1 = e0;
                e1.knowledgeUnitIndex = 1; e1.tile = {9, 4};
                base.enemies = {e0, e1};

                base.properties = {
                    {.tile = {3, 1}, .income = INC_CITY, .owner = OwnerSign::Neutral, .claimedTurn = HORIZON_LONG},
                    {.tile = {4, 3}, .income = INC_CITY, .owner = OwnerSign::Neutral, .claimedTurn = HORIZON_LONG},
                    {.tile = {5, 5}, .income = INC_CITY, .owner = OwnerSign::Neutral, .claimedTurn = HORIZON_LONG},
                };
                const std::vector<TilePoint> all4{{1, 1}, {1, 2}, {1, 4}, {2, 5}};
                for (const TilePoint & st : all4)
                {
                    base.sites.push_back({.tile = st, .owner = OwnerSign::Ours,
                                          .buildingId = QStringLiteral("FACTORY"),
                                          .buildableTemplateIndices = {0, 1, 2}});
                }

                ProductionModelInput inpOff = base;
                inpOff.disableSearchBounds = true;
                const UnifiedProductionModel mdlOn(base);
                const UnifiedProductionModel mdlOff(inpOff);
                const ProductionPlan pOn = mdlOn.planBuilds(all4, FUNDS_4F);
                const ProductionPlan pOff = mdlOff.planBuilds(all4, FUNDS_4F);
                expect(!pOn.budgetExhausted && !pOff.budgetExhausted &&
                       pOn.totalValue == pOff.totalValue &&
                       pOn.todayUtility == pOff.todayUtility &&
                       pOn.tomorrowUtility == pOff.tomorrowUtility &&
                       pOn.spentFunds == pOff.spentFunds &&
                       pOn.orders.size() == pOff.orders.size(),
                       "v5.14(f): 4-factory H=8 cross-wave cash conservation & multi-site trim bound matches bound-off bit-identically");

                // 2. Exact unused-site superset dominance: if P* on 4 sites uses <= 3 sites, subset query hits in 1 work.
                if (pOn.orders.size() < all4.size())
                {
                    std::vector<TilePoint> subSites;
                    for (const auto & ord : pOn.orders)
                        subSites.push_back(ord.tile);
                    for (const TilePoint & st : all4)
                    {
                        if (subSites.size() + 1 < all4.size() &&
                            std::ranges::find(subSites, st) == subSites.end())
                            subSites.push_back(st);
                    }
                    const ProductionPlan pSubCached = mdlOn.planBuilds(subSites, FUNDS_4F);
                    const UnifiedProductionModel mdlFresh(base);
                    const ProductionPlan pSubFresh = mdlFresh.planBuilds(subSites, FUNDS_4F);
                    expect(pSubCached.workUsed == 1 &&
                           pSubCached.totalValue == pSubFresh.totalValue &&
                           pSubCached.spentFunds == pSubFresh.spentFunds &&
                           pSubCached.orders.size() == pSubFresh.orders.size(),
                           "v5.14(f): exactSubsetPlanCache unused-site superset dominance returns O(1) bit-identical plan");
                }
            }

            // 3. Coupled-component dirty == full parity and 1T == 4T == 8T bit-exact score & work parity with 1-work cache hits.
            {
                static constexpr int W = 10, H = 4;
                static constexpr int HORIZON_S = 6;
                static constexpr std::int64_t WORK_S = 200'000'000;
                static constexpr qint32 ID_F1 = 8301, ID_F2 = 8302, ID_F3 = 8303, ID_E1 = 8304;
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W; loc->height = H;
                loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                auto p1 = makePawn(ID_F1, {1, 1}, MP_TANK, COST_TANK, false, false, 0, 0);
                auto p2 = makePawn(ID_F2, {1, 2}, MP_INF, COST_INF, false, false, 0, 0);
                p2.capper = true;
                auto p3 = makePawn(ID_F3, {2, 3}, MP_TANK, COST_TANK, false, false, 0, 0);
                auto pE = makePawn(ID_E1, {6, 1}, MP_TANK, COST_TANK, true, false, 0, 0);
                loc->units = {p1, p2, p3, pE};
                loc->weapon = [](int, int, int d) -> double { return d == 1 ? 55.0 : 0.0; };
                KnownUnit k1 = makeKnown({1, 1}, 0, MP_TANK, 1, 1, true, true, false);
                KnownUnit k2 = makeKnown({1, 2}, 0, MP_INF, 1, 1, true, true, false);
                k2.canCapture = true; k2.captureRate = UNIT_HP_STEPS;
                KnownUnit k3 = makeKnown({2, 3}, 0, MP_TANK, 1, 1, true, true, false);
                KnownUnit kE = makeKnown({6, 1}, 1, MP_TANK, 1, 1, true, true, false);
                const auto know = BattlefieldKnowledge::forTest(W, H, {k1, k2, k3, kE});
                const std::vector<PropertyFacts> props{makeProp(4, 2, NO_OWNER), makeProp(8, 2, 1)};
                PropertyStockField field = PropertyStockDiagnosticFixture::line({
                    .width = W, .horizon = HORIZON_S, .points = 20, .rate = UNIT_HP_STEPS,
                    .movementPoints = MP_INF, .rowX = 1, .carried = 0,
                    .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                    .columns = {{.x = 4, .income = INC_CITY, .owner = OwnerSign::Neutral},
                                {.x = 8, .income = INC_CITY, .owner = OwnerSign::Enemy}}});
                const std::vector<CandidateBundle> c1{
                    makePosCand(0, {1, 1}, {1, 1}, COST_TANK),
                    makePosCand(0, {1, 1}, {3, 1}, COST_TANK),
                    makePosCand(0, {1, 1}, {5, 1}, COST_TANK),
                };
                const std::vector<CandidateBundle> c2{
                    makePosCand(1, {1, 2}, {1, 2}, COST_INF),
                    makePosCand(1, {1, 2}, {3, 2}, COST_INF),
                    makePosCand(1, {1, 2}, {4, 2}, COST_INF),
                };
                const std::vector<CandidateBundle> c3{
                    makePosCand(2, {2, 3}, {2, 3}, COST_TANK),
                    makePosCand(2, {2, 3}, {4, 3}, COST_TANK),
                    makePosCand(2, {2, 3}, {5, 2}, COST_TANK),
                };
                const auto built = buildProb(
                    8300, {{ID_F1, {1, 1}}, {ID_F2, {1, 2}}, {ID_F3, {2, 3}}, {ID_E1, {6, 1}}},
                    {{0, ID_F1, c1}, {1, ID_F2, c2}, {2, ID_F3, c3}}, {NO_STOCK_ROW, 0, NO_STOCK_ROW});
                const std::array<int, 3> startTeam{0, 0, 0};
                const auto runSearchCfg = [&](int threads, bool disableDirty, std::int64_t & workRemOut) {
                    const ScopedUnifiedThreadOverride threadGuard(threads);
                    auto localCopy = std::make_shared<CombatTerrain>(*loc);
                    std::int64_t work = WORK_S;
                    localCopy->workLeft = &work;
                    const ReplyBoard board = mkBoard(W, H, localCopy);
                    const auto res = optimizeUnifiedTeam(
                        *built.problem, know, field, props, *localCopy, board, startTeam, {}, 1, work,
                        neutralHqFn(), zeroSlotsFn(),
                        [](const std::vector<int> &) { return true; },
                        nullptr, {}, disableDirty);
                    workRemOut = work;
                    return res;
                };
                std::int64_t w1 = 0, w4 = 0, w8 = 0, wFull = 0;
                const auto r1 = runSearchCfg(1, false, w1);
                const auto r4 = runSearchCfg(4, false, w4);
                const auto r8 = runSearchCfg(8, false, w8);
                const auto rFull = runSearchCfg(1, true, wFull);
                expect(r1.bestScore.valid && rFull.bestScore.valid &&
                       r1.bestTeam == rFull.bestTeam &&
                       r1.bestScore.worstEconomicValue == rFull.bestScore.worstEconomicValue,
                       "v5.14(f): dirty coupled-component escape matches full sweep bit-identically");
                expect(r1.bestScore.valid && r4.bestScore.valid && r8.bestScore.valid &&
                       r1.bestTeam == r4.bestTeam && r1.bestTeam == r8.bestTeam &&
                       r1.bestScore.worstEconomicValue == r4.bestScore.worstEconomicValue &&
                       r1.bestScore.worstEconomicValue == r8.bestScore.worstEconomicValue &&
                       w1 == w4 && w1 == w8,
                       "v5.14(f): 1-work frozen-snapshot cache hits preserve 1T == 4T == 8T bit-identical team, score, and work");
            }
        }
        // v5.14(h): Permanent Structural Law Suite (capping, attacking, transports, factories, side-swap, Bellman continuity).
        MilliFunds evalLaw24Scenario(bool mirrorEnemyCapper, int hqX,
                                     const std::vector<std::tuple<TilePoint, int, double>> & liveDefs,
                                     bool withFactory, MilliFunds factoryFunds,
                                     bool activeOnHq = false, int activeCarried = 0)
        {
            static constexpr int W24 = 15, H24 = 3, H_TURNS_24 = 10;
            static constexpr qint32 ID_BASE_24 = 9240;
            static constexpr std::uint64_t SESS_24 = 9240;
            static constexpr double DMG_TANK_INF_24 = 100.0, DMG_TANK_TANK_24 = 55.0;
            const TilePoint capPos = activeOnHq ? TilePoint{hqX, 1} : TilePoint{0, 1};
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W24; loc->height = H24;
            loc->grids = {makeGrid(W24, H24, [](int, int) { return 1; })};
            auto capPawn = makePawn(ID_BASE_24, capPos, MP_INF, COST_INF, mirrorEnemyCapper, false, 0, 0);
            capPawn.capper = true;
            loc->units.push_back(capPawn);
            KnownUnit kCap = makeKnown(capPos, mirrorEnemyCapper ? 1 : 0, MP_INF, 1, 1, true, true, false);
            kCap.unitId = QStringLiteral("INFANTRY"); kCap.canCapture = true; kCap.captureRate = CAP_FULL;
            kCap.capturePoints = activeCarried;
            std::vector<KnownUnit> knowns{kCap};
            std::vector<double> defDmgs(1 + liveDefs.size(), 0.0);
            for (std::size_t i = 0; i < liveDefs.size(); ++i)
            {
                const auto & [pos, mp, dmg] = liveDefs[i];
                loc->units.push_back(makePawn(ID_BASE_24 + 1 + static_cast<qint32>(i), pos, mp, COST_TANK, !mirrorEnemyCapper, false, 0, 0));
                KnownUnit kd = makeKnown(pos, mirrorEnemyCapper ? 0 : 1, mp, 1, 1, true, true, false);
                kd.unitId = QStringLiteral("LIGHT_TANK");
                knowns.push_back(kd);
                defDmgs[1 + i] = dmg;
            }
            loc->weapon = [defDmgs](int a, int d, int) {
                return (d == 0 && a > 0 && static_cast<std::size_t>(a) < defDmgs.size()) ? defDmgs[static_cast<std::size_t>(a)] : 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W24, H24, knowns);
            PropertyFacts hq = makeProp(hqX, 1, mirrorEnemyCapper ? 0 : 1, false, ObjectiveKind::Headquarters);
            if (activeOnHq && activeCarried > 0)
            {
                hq.capturePoints = activeCarried;
                hq.capturerIndex = 0;
            }
            PropertyFacts hqOwnerCity = makeProp(W24 - 1, 0, mirrorEnemyCapper ? 0 : 1);
            hqOwnerCity.capturable = false;
            const std::vector<PropertyFacts> props{hq, hqOwnerCity};
            const auto field = makeEmptyField(W24);
            ProductionModelInput prodIn;
            prodIn.width = W24; prodIn.height = H24; prodIn.horizonTurns = H_TURNS_24;
            prodIn.planWorkBudget = TEST_WORK; prodIn.grids = loc->grids;
            prodIn.currentFunds = mirrorEnemyCapper ? factoryFunds : 0;
            ProductionUnitTemplate infT = makeAvTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF, 1, 1, -1, true, true, {0.0, 0.0});
            ProductionUnitTemplate tankT = makeAvTmpl(QStringLiteral("LIGHT_TANK"), COST_TANK, MP_TANK, 1, 1, -1, true, false, {DMG_TANK_INF_24, DMG_TANK_TANK_24});
            prodIn.templates = {infT, tankT};
            if (withFactory)
            {
                prodIn.sites = {{.tile = {hqX + 2, 1}, .owner = mirrorEnemyCapper ? OwnerSign::Ours : OwnerSign::Enemy,
                                 .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {1},
                                 .ownerAvailableFunds = factoryFunds, .ownerLiquidFunds = factoryFunds, .ownerIncome = 0}};
            }
            UnifiedProductionModel prodModel(std::move(prodIn));
            std::vector<KnownUnitLink> links{{ID_BASE_24, capPos}};
            for (std::size_t i = 0; i < liveDefs.size(); ++i)
                links.push_back({ID_BASE_24 + 1 + static_cast<qint32>(i), std::get<0>(liveDefs[i])});
            std::vector<AssignmentActor> actors;
            std::vector<std::int32_t> stockRows;
            if (!mirrorEnemyCapper)
            {
                actors.push_back({0, ID_BASE_24, {makePosCand(0, capPos, capPos, COST_INF)}});
                stockRows.push_back(NO_STOCK_ROW);
            }
            const auto built = buildProb(SESS_24, links, actors, stockRows);
            std::int64_t work = TEST_WORK; loc->workLeft = &work;
            const ReplyBoard board = mkBoard(W24, H24, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn(), &prodModel);
            const std::vector<int> choice(actors.size(), 0);
            const UnifiedTeamScore s = ev.evaluate(choice);
            if (!s.valid)
                return -1;
            return mirrorEnemyCapper ? s.ownCaptureRisk : s.postReplyStock;
        }

        bool checkLawATWithdrawalReplay(bool mirrored)
        {
            static constexpr int width = 3, height = 1, target = 0, opener = 1, finisher = 2;
            static constexpr int moveCost = 1, meleeRange = 1;
            static constexpr int firstId = 8312, secondId = 8313, thirdId = 8314;
            static constexpr double openingDamage = 70.0, finishingDamage = 60.0, counterDamage = 50.0;
            static constexpr double expectedTargetHp = 4.0;
            const auto mirror = [mirrored](int x) { return TilePoint{mirrored ? width - 1 - x : x, 0}; };
            const TilePoint targetTile = mirror(1), openingTile = mirror(0), finishingTile = mirror(2);
            CombatTerrain terrain;
            terrain.width = width;
            terrain.height = height;
            terrain.grids = {makeGrid(width, height, [](int, int) { return moveCost; })};
            terrain.units = {
                makePawn(mirrored ? thirdId : firstId, targetTile, moveCost, COST_TANK, false, false, 0, 0),
                makePawn(secondId, openingTile, moveCost, COST_INF, true, false, 0, 0),
                makePawn(mirrored ? firstId : thirdId, finishingTile, moveCost, COST_HELI, true, false, 0, 0),
            };
            terrain.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };
            std::int64_t work = TEST_WORK;
            terrain.workLeft = &work;
            auto tile = std::make_shared<ReplyTileFacts>();
            tile->target = targetTile;
            tile->shooters = {
                {.shooterIndex = opener, .tile = openingTile, .dayStartHpSteps = UNIT_HP_STEPS,
                 .distance = meleeRange, .live = true, .direct = true, .firingTiles = {openingTile}, .cost = COST_INF},
                {.shooterIndex = finisher, .tile = finishingTile, .dayStartHpSteps = UNIT_HP_STEPS,
                 .distance = meleeRange, .live = true, .direct = true, .firingTiles = {finishingTile}, .cost = COST_HELI},
            };
            auto facts = std::make_shared<ReplyFacts>();
            facts->tile = tile;
            facts->actorRealHp = UNIT_HP_STEPS;
            facts->shots = {{.rawBase = openingDamage, .withAmmo = openingDamage, .counterRawBase = counterDamage},
                            {.rawBase = finishingDamage, .withAmmo = finishingDamage, .counterRawBase = counterDamage}};
            auto defender = makePosCand(target, targetTile, targetTile, COST_TANK);
            defender.replyFacts = facts;
            const int targetId = terrain.units[target].engineUnitId;
            const std::array<PlanReplyAction, 1> actions{{{&defender, targetId, 0}}};
            ResolvedPlanReply setup;
            setup.targets = {{.target = {targetId, UNIT_HP_STEPS, COST_TANK}}};
            setup.entries = {{.pFacts = facts.get(), .destination = targetTile, .shooterSlots = {0, 1}}};
            setup.startHp = {{opener, UNIT_HP_STEPS}, {finisher, UNIT_HP_STEPS}};
            const std::array full{OpeningLaneShot{opener, target, openingTile}, OpeningLaneShot{finisher, target, finishingTile}};
            const std::span<const OpeningLaneShot> surviving = std::span<const OpeningLaneShot>(full).last(1);
            std::vector<TilePoint> locations;
            FlatIntMap<int> rounded;
            FlatIntMap<double> real;
            const auto run = [&](std::span<const OpeningLaneShot> shots) {
                rounded.clear();
                real.clear();
                return combatPlanReply(setup, actions, terrain, locations, rounded, nullptr, &real, nullptr, nullptr,
                                       nullptr, nullptr, nullptr, nullptr, nullptr, shots);
            };
            const auto doubleTap = run(full);
            if (!doubleTap || doubleTap->reply.shots.size() != full.size() || doubleTap->reply.outcomes.front().hp != 0.0)
                return false;
            const auto withdrawn = run(surviving);
            if (!withdrawn || withdrawn->reply.shots.size() != surviving.size() ||
                withdrawn->reply.outcomes.front().hp != expectedTargetHp ||
                !real.contains(opener) || real.at(opener) != UNIT_HP_STEPS || !real.contains(finisher))
                return false;
            const auto hpAfterCounter = real.at(finisher);
            const auto survivorShot = withdrawn->reply.shots.front();
            setup.entries.front().shooterSlots.erase(setup.entries.front().shooterSlots.begin());
            const auto standalone = run(surviving);
            if (!standalone || standalone->reply.shots.size() != surviving.size() || !real.contains(finisher))
                return false;
            const auto standaloneShot = standalone->reply.shots.front();
            return standalone->reply.outcomes.front().hp == expectedTargetHp &&
                hpAfterCounter < UNIT_HP_STEPS && hpAfterCounter == real.at(finisher) &&
                survivorShot.targetCapital == standaloneShot.targetCapital &&
                survivorShot.counterCost == standaloneShot.counterCost && survivorShot.firingTile == finishingTile;
        }

        bool checkLawAUAlternativeWave(bool mirrored)
        {
            static constexpr int width = 5, height = 4, melee = 1;
            static constexpr int victim = 0, otherVictim = 1, heavy = 2;
            static constexpr int cheapCount = 3;
            static constexpr int firstCheap = heavy + 1;
            static constexpr int sessionId = 8315;
            static constexpr double lethalDamage = 100.0, waveDamage = 34.0;
            const auto mirror = [mirrored](TilePoint tile) {
                if (mirrored)
                    tile.x = width - 1 - tile.x;
                return tile;
            };
            const TilePoint victimTile = mirror({2, 1}), otherTile = mirror({1, 0}), heavyTile = mirror({2, 0});
            const std::array cheapTiles{mirror({1, 1}), mirror({3, 1}), mirror({2, 2})};
            CombatTerrain terrain;
            terrain.width = width;
            terrain.height = height;
            terrain.grids = {makeGrid(width, height, [](int, int) { return melee; })};
            terrain.units = {
                makePawn(sessionId + victim, victimTile, melee, COST_TANK, false, false, 0, 0),
                makePawn(sessionId + otherVictim, otherTile, melee, COST_INF, false, false, 0, 0),
                makePawn(sessionId + heavy, heavyTile, melee, COST_TANK, true, false, 0, 0),
            };
            auto victimTileFacts = std::make_shared<ReplyTileFacts>();
            auto otherTileFacts = std::make_shared<ReplyTileFacts>();
            victimTileFacts->target = victimTile;
            otherTileFacts->target = otherTile;
            const auto addShooter = [](ReplyTileFacts & tile, int index, TilePoint from, MilliFunds cost) {
                tile.shooters.push_back({.slot = index, .shooterIndex = index, .tile = from, .dayStartHpSteps = UNIT_HP_STEPS,
                    .distance = melee, .live = true, .direct = true, .firingTiles = {from}, .cost = cost});
            };
            addShooter(*victimTileFacts, heavy, heavyTile, COST_TANK);
            addShooter(*otherTileFacts, heavy, heavyTile, COST_TANK);
            auto facts = std::make_shared<ReplyFacts>();
            auto otherFacts = std::make_shared<ReplyFacts>();
            facts->tile = victimTileFacts;
            facts->actorRealHp = UNIT_HP_STEPS;
            otherFacts->tile = otherTileFacts;
            otherFacts->actorRealHp = UNIT_HP_STEPS;
            facts->shots = {{.rawBase = lethalDamage, .withAmmo = lethalDamage}};
            otherFacts->shots = facts->shots;
            ResolvedPlanReply setup;
            setup.startHp[heavy] = UNIT_HP_STEPS;
            for (int i = 0; i < cheapCount; ++i)
            {
                const int index = firstCheap + i;
                terrain.units.push_back(makePawn(sessionId + index, cheapTiles[i], melee, COST_INF, true, false, 0, 0));
                addShooter(*victimTileFacts, index, cheapTiles[i], COST_INF);
                facts->shots.push_back({.rawBase = waveDamage, .withAmmo = waveDamage});
                setup.startHp[index] = UNIT_HP_STEPS;
            }
            auto target = makePosCand(victim, victimTile, victimTile, COST_TANK);
            auto otherTarget = makePosCand(otherVictim, otherTile, otherTile, COST_INF);
            target.replyFacts = facts;
            otherTarget.replyFacts = otherFacts;
            const std::array<PlanReplyAction, 2> actions{{
                {&target, sessionId + victim, victim}, {&otherTarget, sessionId + otherVictim, otherVictim}}};
            setup.targets = {{.target = {sessionId + victim, UNIT_HP_STEPS, COST_TANK}},
                             {.target = {sessionId + otherVictim, UNIT_HP_STEPS, COST_INF}}};
            setup.entries = {{.pFacts = facts.get(), .destination = victimTile, .shooterSlots = {0, 1, 2, 3}},
                             {.pFacts = otherFacts.get(), .destination = otherTile, .shooterSlots = {0}}};
            terrain.policy = TacticalReply::TargetUnit;
            terrain.replyTarget = sessionId + victim;
            terrain.ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };
            std::int64_t work = TEST_WORK;
            terrain.workLeft = &work;
            std::vector<TilePoint> locations;
            FlatIntMap<int> remaining;
            const auto run = [&](const ReplyWaveExclusions & exclusions) {
                return combatPlanReply(setup, actions, terrain, locations, remaining, nullptr, nullptr, nullptr,
                                       nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, std::nullopt, exclusions);
            };
            const auto execute = run({});
            if (!execute || execute->reply.shots.size() != 1 || execute->reply.shots.front().target != victim ||
                execute->pool[execute->reply.shots.front().shooter] != heavy)
                return false;
            const std::array withdrawn{heavy};
            const auto wave = run({.withdrawn = withdrawn});
            if (!wave || wave->reply.shots.size() != cheapCount || !wave->reply.outcomes[victim].destroyed ||
                wave->reply.outcomes[otherVictim].destroyed || !std::ranges::all_of(wave->reply.shots, [&](const auto & shot) {
                    return shot.target == victim && wave->pool[shot.shooter] != heavy;
                }))
                return false;
            const auto redeployed = run({.withdrawn = {}, .reassignedShooter = heavy, .reopenedTarget = victim});
            if (!redeployed || redeployed->reply.shots.size() != cheapCount + 1 ||
                !redeployed->reply.outcomes[victim].destroyed || !redeployed->reply.outcomes[otherVictim].destroyed ||
                redeployed->pool[redeployed->reply.shots.back().shooter] != heavy ||
                redeployed->reply.shots.back().target != otherVictim)
                return false;

            std::vector<KnownUnit> known;
            std::vector<KnownUnitLink> links;
            for (const auto & pawn : terrain.units)
            {
                known.push_back(makeKnown(pawn.tile, pawn.enemy ? 1 : 0, melee, melee, melee,
                                           pawn.enemy, pawn.enemy, false));
                links.push_back({pawn.engineUnitId, pawn.tile});
            }
            terrain.weapon = [](int attacker, int defender, int distance) {
                if (distance == melee && attacker == heavy && (defender == victim || defender == otherVictim))
                    return lethalDamage;
                if (distance == melee && attacker >= firstCheap && defender == victim)
                    return waveDamage;
                return 0.0;
            };
            const auto loc = std::make_shared<CombatTerrain>(std::move(terrain));
            const auto knowledge = BattlefieldKnowledge::forTest(width, height, known);
            const auto built = buildProb(sessionId, links,
                {{victim, sessionId + victim, {target}}, {otherVictim, sessionId + otherVictim, {otherTarget}}},
                {NO_STOCK_ROW, NO_STOCK_ROW});
            const auto field = makeEmptyField(width);
            const auto board = mkBoard(width, height, loc);
            UnifiedTeamEvaluator evaluator(*built.problem, knowledge, field, {}, *loc, board, 1, work,
                                           neutralHqFn(), zeroSlotsFn());
            const std::array team{0, 0};
            const auto score = evaluator.evaluate(team);
            return score.valid && score.realizedMaterial == -(COST_TANK + COST_INF);
        }

        bool checkLawAVBridgeHandoff(bool mirrored, bool chain)
        {
            static constexpr int width = 7, height = 2, lane = 1, melee = 1, transitMove = 2;
            static constexpr int targetIndex = 0, followerIndex = 1, blockerIndex = 2;
            static constexpr int firstChainX = 2, endChainX = 5;
            static constexpr int fixtureId = 8324;
            static constexpr double lethalDamage = 105.0;
            const auto mirror = [mirrored](int x, int y) { return TilePoint{mirrored ? width - 1 - x : x, y}; };
            const TilePoint targetTile = mirror(0, lane), bridge = mirror(1, lane), followerTile = mirror(1, 0);
            CombatTerrain terrain;
            terrain.width = width;
            terrain.height = height;
            terrain.grids = {makeGrid(width, height, [followerTile](int x, int y) {
                return y == lane || TilePoint{x, y} == followerTile ? melee : IMPASSABLE_COST;
            })};
            terrain.units = {
                makePawn(fixtureId + targetIndex, targetTile, 0, COST_HELI, false, true, 0, 0),
                makePawn(fixtureId + followerIndex, followerTile, melee, COST_TANK, true, false, 0, 0),
                makePawn(fixtureId + blockerIndex, bridge, chain ? melee : transitMove, COST_HTANK, true, false, 0, 0),
            };
            const int lastOccupied = chain ? endChainX - 1 : firstChainX;
            for (int x = firstChainX; x <= lastOccupied; ++x)
            {
                terrain.units.push_back(makePawn(fixtureId + x + blockerIndex, mirror(x, lane), chain ? melee : 0,
                                                 COST_INF, true, false, 0, 0));
            }
            auto facts = std::make_shared<ReplyFacts>();
            auto tile = std::make_shared<ReplyTileFacts>();
            tile->target = targetTile;
            tile->shooters = {{.slot = followerIndex, .shooterIndex = followerIndex, .tile = followerTile,
                .dayStartHpSteps = UNIT_HP_STEPS, .distance = melee, .live = true, .direct = true,
                .firingTiles = {bridge}, .cost = COST_TANK}};
            facts->tile = tile;
            facts->actorRealHp = UNIT_HP_STEPS;
            facts->shots = {{.rawBase = lethalDamage, .withAmmo = lethalDamage}};
            auto target = makePosCand(targetIndex, targetTile, targetTile, COST_HELI);
            target.replyFacts = facts;
            const std::array<PlanReplyAction, 1> actions{{{&target, fixtureId + targetIndex, targetIndex}}};
            ResolvedPlanReply setup;
            setup.targets = {{.target = {fixtureId + targetIndex, UNIT_HP_STEPS, COST_HELI}}};
            setup.entries = {{.pFacts = facts.get(), .destination = targetTile, .shooterSlots = {0}}};
            setup.startHp[followerIndex] = UNIT_HP_STEPS;
            std::int64_t work = TEST_WORK;
            terrain.workLeft = &work;
            std::vector<TilePoint> locations;
            FlatIntMap<int> remaining;
            const auto reply = combatPlanReply(setup, actions, terrain, locations, remaining);
            if (!reply || reply->reply.shots.size() != 1 || !reply->reply.outcomes.front().destroyed ||
                reply->reply.shots.front().firingTile != bridge || locations[followerIndex] != bridge)
                return false;
            const TilePoint blockerEndpoint = mirror(chain ? firstChainX : firstChainX + 1, lane);
            if (locations[blockerIndex] != blockerEndpoint)
                return false;
            for (int x = firstChainX; x <= lastOccupied; ++x)
            {
                if (locations[blockerIndex + 1 + x - firstChainX] != mirror(chain ? x + 1 : x, lane))
                    return false;
            }
            return true;
        }

        bool checkLawAWSuperadditiveProductionBound(bool mirrored)
        {
            static constexpr int W = 7, H = 3, HORIZON = 10;
            static constexpr int MP_HEAVY = 5, MP_CLEAR = 5, MP_EN_TGT = 4, MP_EN_CTR = 5;
            static constexpr int SLOTS = 4;
            static constexpr double DMG_KILL = 100.0, DMG_SCRATCH = 10.0, DMG_CTR_60 = 60.0, DMG_CTR_65 = 65.0;
            static constexpr MilliFunds COST_CLEAR = 7'000'000, COST_HEAVY = 16'000'000, COST_TGT = 20'000'000;
            static constexpr MilliFunds BUDGET = COST_CLEAR + COST_HEAVY;
            const auto mirror = [mirrored](int x, int y) { return TilePoint{mirrored ? W - 1 - x : x, y}; };
            ProductionModelInput inp;
            inp.width = W;
            inp.height = H;
            inp.horizonTurns = HORIZON;
            inp.currentFunds = BUDGET;
            inp.nextTurnIncome = 0;
            inp.computeOwnSiteSurpluses = false;
            inp.computeEnemySiteSurpluses = false;
            inp.planWorkBudget = TEST_WORK;
            inp.grids = {makeGrid(W, H, [](int, int) { return 1; })};

            ProductionUnitTemplate heavy = makeAvTmpl(QStringLiteral("MD_TANK"), COST_HEAVY, MP_HEAVY, 1, 1, -1, true, false, {0.0, 0.0});
            heavy.gridId = 0;
            heavy.baseDamageVsEnemy = {DMG_KILL, DMG_SCRATCH, DMG_SCRATCH};
            heavy.returnDamageFromEnemy = {0.0, DMG_CTR_60, DMG_CTR_60};
            heavy.enemyFirstStrikeVsMe = {0.0, DMG_CTR_65, DMG_CTR_65};
            heavy.counterDamageWhenStruck = {0.0, DMG_SCRATCH, DMG_SCRATCH};

            ProductionUnitTemplate clearer = makeAvTmpl(QStringLiteral("LIGHT_TANK"), COST_CLEAR, MP_CLEAR, 1, 1, -1, true, false, {0.0, 0.0});
            clearer.gridId = 0;
            clearer.baseDamageVsEnemy = {0.0, DMG_KILL, DMG_KILL};
            clearer.returnDamageFromEnemy = {0.0, 0.0, 0.0};
            clearer.enemyFirstStrikeVsMe = {0.0, 0.0, 0.0};
            clearer.counterDamageWhenStruck = {0.0, 0.0, 0.0};

            inp.templates = {heavy, clearer};
            inp.sites = {
                {.tile = mirror(0, 0), .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {1}},
                {.tile = mirror(0, 1), .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}},
            };
            ProductionEnemyUnit tgt;
            tgt.tile = mirror(3, 1);
            tgt.gridId = 0;
            tgt.hp = static_cast<double>(UNIT_HP_STEPS);
            tgt.replacementCost = COST_TGT;
            tgt.movementPoints = MP_EN_TGT;
            tgt.canMoveAndFire = true;
            tgt.directAttackSlots = SLOTS;
            ProductionEnemyUnit ctr1;
            ctr1.tile = mirror(2, 0);
            ctr1.gridId = 0;
            ctr1.hp = static_cast<double>(UNIT_HP_STEPS);
            ctr1.replacementCost = COST_CLEAR;
            ctr1.movementPoints = MP_EN_CTR;
            ctr1.canMoveAndFire = true;
            ctr1.directAttackSlots = SLOTS;
            ProductionEnemyUnit ctr2 = ctr1;
            ctr2.tile = mirror(2, 2);
            inp.enemies = {tgt, ctr1, ctr2};

            const UnifiedProductionModel mdl(inp);
            const std::vector<double> covNone{0.0, 0.0, 0.0};
            const std::vector<double> covBothCounters{0.0, 1.0, 1.0};
            const std::vector<std::int32_t> noClaims{};

            const auto baseOutcome = UnifiedProductionInternalAccess::initialProductionState(mdl, BUDGET, covNone, noClaims);
            auto covBothOutcome = UnifiedProductionInternalAccess::initialProductionState(mdl, BUDGET, covBothCounters, noClaims);
            auto optOutcome = baseOutcome;
            optOutcome.optimisticNoOtherEnemyCounter = true;

            const auto baseState = UnifiedProductionInternalAccess::searchStateFromOutcome(mdl, baseOutcome, 1);
            const auto covBothState = UnifiedProductionInternalAccess::searchStateFromOutcome(mdl, covBothOutcome, 1);
            const auto optState = UnifiedProductionInternalAccess::searchStateFromOutcome(mdl, optOutcome, 1);

            const auto scBase = UnifiedProductionInternalAccess::scoreSiteTemplate(mdl, 1, 0, 0, baseState, nullptr);
            const auto scCovBoth = UnifiedProductionInternalAccess::scoreSiteTemplate(mdl, 1, 0, 0, covBothState, nullptr);
            const auto scOpt = UnifiedProductionInternalAccess::scoreSiteTemplate(mdl, 1, 0, 0, optState, nullptr);
            if (scCovBoth.combatGain <= 0 || scOpt.combatGain < scCovBoth.combatGain || scOpt.utility < scCovBoth.utility)
                return false;
            if (scBase.combatGain >= scCovBoth.combatGain)
                return false;

            const std::array<TilePoint, 2> openSites{mirror(0, 0), mirror(0, 1)};
            const auto plan = mdl.planBuilds(openSites, BUDGET);
            const std::array<TilePoint, 1> onlySite0{mirror(0, 0)};
            const std::array<TilePoint, 1> onlySite1{mirror(0, 1)};
            const auto planOnly0 = mdl.planBuilds(onlySite0, BUDGET);
            const auto planOnly1 = mdl.planBuilds(onlySite1, BUDGET);
            return !plan.budgetExhausted && plan.totalValue >= planOnly0.totalValue &&
                plan.totalValue >= planOnly1.totalValue && plan.totalValue > plan.saveOnlyValue;
        }

        bool checkLawAXSafeFiringSquareAndCancel(bool mirrored)
        {
            static constexpr int W = 5, H = 4, MELEE = 1, MOVE_FLAK = 6, MOVE_GUARD = 1;
            static constexpr int TARGET_KI = 0, GUARD1_KI = 1, FLAK_KI = 2, GUARD2_KI = 3;
            static constexpr int BASE_ID = 8340;
            static constexpr int HIGH_STARS = 2, ZERO_STARS = 0;
            static constexpr double LETHAL = 100.0;
            const auto mirror = [mirrored](int x, int y) { return TilePoint{mirrored ? W - 1 - x : x, y}; };
            const TilePoint heliTile = mirror(2, 1);
            const TilePoint exposedSq = mirror(3, 1);
            const TilePoint safeSq = mirror(1, 1);
            const TilePoint guard1Tile = mirror(4, 1);
            const TilePoint guard2Tile = mirror(0, 1);
            const TilePoint flakTile = mirror(2, 3);

            auto evalCase = [&](bool addSecondGuard, const std::vector<TilePoint> & flakFiringTiles, bool flakCanShoot) {
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W;
                loc->height = H;
                loc->grids = {makeGrid(W, H, [](int, int) { return MELEE; })};
                loc->terrainAwareFiringTile = true;
                loc->defense = [exposedSq](int, TilePoint at) {
                    return TerrainDefenseRule{.stars = (at == exposedSq ? HIGH_STARS : ZERO_STARS)};
                };
                loc->units = {
                    makePawn(BASE_ID + TARGET_KI, heliTile, 0, COST_HELI, false, false, 0, 0),
                    makePawn(BASE_ID + GUARD1_KI, guard1Tile, MOVE_GUARD, COST_HTANK, false, false, 0, 0),
                    makePawn(BASE_ID + FLAK_KI, flakTile, MOVE_FLAK, COST_TANK, true, false, 0, 0),
                };
                std::vector<KnownUnit> known{
                    makeKnown(heliTile, 0, 0, MELEE, MELEE, false, true, false),
                    makeKnown(guard1Tile, 0, MOVE_GUARD, MELEE, MELEE, true, true, false),
                    makeKnown(flakTile, 1, MOVE_FLAK, MELEE, MELEE, true, true, false),
                };
                std::vector<KnownUnitLink> links{
                    {BASE_ID + TARGET_KI, heliTile},
                    {BASE_ID + GUARD1_KI, guard1Tile},
                    {BASE_ID + FLAK_KI, flakTile},
                };
                if (addSecondGuard)
                {
                    loc->units.push_back(makePawn(BASE_ID + GUARD2_KI, guard2Tile, MOVE_GUARD, COST_HTANK, false, false, 0, 0));
                    known.push_back(makeKnown(guard2Tile, 0, MOVE_GUARD, MELEE, MELEE, true, true, false));
                    links.push_back({BASE_ID + GUARD2_KI, guard2Tile});
                }
                loc->weapon = [flakCanShoot, addSecondGuard](int att, int def, int dist) {
                    if (dist != MELEE)
                        return 0.0;
                    if (flakCanShoot && att == FLAK_KI && def == TARGET_KI)
                        return LETHAL;
                    if (att == GUARD1_KI && def == FLAK_KI)
                        return LETHAL;
                    if (addSecondGuard && att == GUARD2_KI && def == FLAK_KI)
                        return LETHAL;
                    return 0.0;
                };
                loc->ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };

                auto tileFacts = std::make_shared<ReplyTileFacts>();
                tileFacts->target = heliTile;
                auto facts = std::make_shared<ReplyFacts>();
                facts->tile = tileFacts;
                facts->actorRealHp = UNIT_HP_STEPS;
                if (flakCanShoot && !flakFiringTiles.empty())
                {
                    tileFacts->shooters.push_back({
                        .slot = FLAK_KI, .shooterIndex = FLAK_KI, .tile = flakTile,
                        .dayStartHpSteps = UNIT_HP_STEPS, .distance = MELEE, .live = true, .direct = true,
                        .firingTiles = flakFiringTiles, .cost = COST_TANK});
                    facts->shots.push_back({.rawBase = LETHAL, .withAmmo = LETHAL, .counterRawBase = 0.0});
                }
                CandidateBundle heliWait = makePosCand(TARGET_KI, heliTile, heliTile, COST_HELI);
                heliWait.replyFacts = facts;
                CandidateBundle guard1Wait = makePosCand(GUARD1_KI, guard1Tile, guard1Tile, COST_HTANK);
                std::vector<AssignmentActor> actors{
                    {TARGET_KI, BASE_ID + TARGET_KI, {heliWait}},
                    {GUARD1_KI, BASE_ID + GUARD1_KI, {guard1Wait}},
                };
                std::vector<std::int32_t> stockRows{NO_STOCK_ROW, NO_STOCK_ROW};
                if (addSecondGuard)
                {
                    actors.push_back({GUARD2_KI, BASE_ID + GUARD2_KI, {makePosCand(GUARD2_KI, guard2Tile, guard2Tile, COST_HTANK)}});
                    stockRows.push_back(NO_STOCK_ROW);
                }
                const auto know = BattlefieldKnowledge::forTest(W, H, std::move(known));
                const auto built = buildProb(static_cast<std::uint64_t>(BASE_ID + (addSecondGuard ? 2 : 0) + (mirrored ? 1 : 0)),
                                             links, std::move(actors), stockRows);
                const auto field = makeEmptyField(W);
                std::int64_t work = TEST_WORK;
                loc->workLeft = &work;
                const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, know, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                const std::vector<int> choices(built.problem->actors().size(), 0);
                return ev.evaluate(choices);
            };

            // Part 1: safe alternative square kills K-Heli cleanly instead of withdrawing after exposed square fails.
            const auto scoreSafeAlt = evalCase(false, {exposedSq, safeSq}, true);
            const auto scoreExposedOnly = evalCase(false, {exposedSq}, true);
            const auto scoreSafeDirect = evalCase(false, {safeSq}, true);
            if (!scoreSafeAlt.valid || !scoreExposedOnly.valid || !scoreSafeDirect.valid)
                return false;
            if (scoreSafeAlt.worstEconomicValue >= scoreExposedOnly.worstEconomicValue ||
                scoreSafeAlt.worstEconomicValue != scoreSafeDirect.worstEconomicValue)
                return false;

            // Part 2: when EVERY firing square loses value over time, canceling/withdrawing still wins.
            const auto scoreBothPunished = evalCase(true, {exposedSq, safeSq}, true);
            const auto scoreCancelRef = evalCase(true, {}, false);
            return scoreBothPunished.valid && scoreCancelRef.valid &&
                scoreBothPunished.worstEconomicValue == scoreCancelRef.worstEconomicValue &&
                scoreSafeAlt.worstEconomicValue < scoreBothPunished.worstEconomicValue;
        }

        bool checkLawAYSameTurnRendezvousResupply(bool mirrored)
        {
            static constexpr int W = 7, H = 4, MELEE = 1;
            static constexpr int ARTY_KI = 0, APC_KI = 1, EN_KI = 2;
            static constexpr int BASE_ID = 8360;
            static constexpr int MAX_FUEL = 50, LOW_FUEL = 1, MAX_AMMO = 6;
            static constexpr double ARTY_DMG = 80.0;
            const auto mirror = [mirrored](int x, int y) { return TilePoint{mirrored ? W - 1 - x : x, y}; };
            const TilePoint artyStart = mirror(0, 0), artyMeet = mirror(2, 0);
            const TilePoint apcStart = mirror(5, 0), apcMeet = mirror(3, 0);
            const TilePoint enTile = mirror(2, 3);

            // Part 1: joint same-turn rendezvous resupply + execution order + empty-ammo forward combat credit.
            {
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W;
                loc->height = H;
                loc->grids = {makeGrid(W, H, [](int, int) { return MELEE; })};
                auto pArty = makePawn(BASE_ID + ARTY_KI, artyStart, MP_ARTY, COST_ARTY, false, false, 0, 0);
                pArty.ammoByWeapon = {0, -1};
                pArty.maxAmmoByWeapon = {MAX_AMMO, -1};
                pArty.fuel = LOW_FUEL;
                pArty.maxFuel = MAX_FUEL;
                auto pApc = makePawn(BASE_ID + APC_KI, apcStart, MP_TANK, COST_HELI, false, false, 0, 0);
                pApc.hasNativeWeapon = false;
                pApc.supportsUnits = true;
                auto pEn = makePawn(BASE_ID + EN_KI, enTile, 0, COST_TANK, true, false, 0, 0);
                loc->units = {pArty, pApc, pEn};
                loc->weaponSlots = [](int att, int def, int dist) -> std::array<double, 2> {
                    if (att == ARTY_KI && def == EN_KI && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R)
                        return {ARTY_DMG, 0.0};
                    return {0.0, 0.0};
                };
                loc->ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };
                const auto know = BattlefieldKnowledge::forTest(W, H, {
                    makeKnown(artyStart, 0, MP_ARTY, ARTY_MIN_R, ARTY_MAX_R, true, false, false),
                    makeKnown(apcStart, 0, MP_TANK, MELEE, MELEE, false, true, false),
                    makeKnown(enTile, 1, 0, MELEE, MELEE, true, true, false),
                });
                CandidateBundle artyWait = makePosCand(ARTY_KI, artyStart, artyStart, COST_ARTY);
                CandidateBundle artyMove = makePosCand(ARTY_KI, artyStart, artyMeet, COST_ARTY);
                artyMove.bundle.path = {artyStart, mirror(1, 0), artyMeet};
                artyMove.movementCost = 2;
                artyMove.movementFuelCost = 2;
                CandidateBundle apcWait = makePosCand(APC_KI, apcStart, apcStart, COST_HELI);
                CandidateBundle apcMove = makePosCand(APC_KI, apcStart, apcMeet, COST_HELI);
                apcMove.bundle.path = {apcStart, mirror(4, 0), apcMeet};
                CandidateBundle apcRation = makePosCand(APC_KI, apcStart, apcMeet, COST_HELI);
                apcRation.bundle.path = {apcStart, mirror(4, 0), apcMeet};
                apcRation.bundle.components.push_back(serviceComponent({
                    .serviceKind = ServiceActionKind::SupportAll,
                    .supportAction = SupportActionCode::Ration,
                    .refillsFuel = true,
                    .refillsAmmo = true,
                }));
                const auto built = buildProb(static_cast<std::uint64_t>(BASE_ID + (mirrored ? 1 : 0)),
                    {{BASE_ID + ARTY_KI, artyStart}, {BASE_ID + APC_KI, apcStart}, {BASE_ID + EN_KI, enTile}},
                    {{ARTY_KI, BASE_ID + ARTY_KI, {artyWait, artyMove}},
                     {APC_KI, BASE_ID + APC_KI, {apcWait, apcMove, apcRation}}},
                    {NO_STOCK_ROW, NO_STOCK_ROW});
                const auto field = makeEmptyField(W);
                std::int64_t work = TEST_WORK;
                loc->workLeft = &work;
                const ReplyBoard board = mkBoard(W, H, loc);
                const std::vector<int> start{0, 0};
                const auto res = optimizeUnifiedTeam(
                    *built.problem, know, field, {}, *loc, board, start, start, 1, work, neutralHqFn(), zeroSlotsFn(), nullptr);
                if (!res.bestScore.valid || res.bestTeam.size() != 2 || res.bestTeam[0] != 1 || res.bestTeam[1] != 2)
                    return false;
                UnifiedTeamEvaluator ev(*built.problem, know, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                const std::array<int, 2> noRation{1, 1};
                const auto sNoRation = ev.evaluate(noRation);
                if (!sNoRation.valid || res.bestScore.worstEconomicValue <= sNoRation.worstEconomicValue)
                    return false;
                const auto replay = replayMasterAssignment(*built.problem, res.bestTeam);
                if (replay.error != MasterAssignmentReplayError::None)
                    return false;
                const auto ord = replay.plan.executionOrder();
                const auto artyAct = replay.actionIndices[0];
                const auto apcAct = replay.actionIndices[1];
                if (!ord.cycleMembers.empty() ||
                    std::ranges::find(ord.order, artyAct) >= std::ranges::find(ord.order, apcAct))
                    return false;
            }

            // Part 2: symmetric enemy autoRation ammo-refill credit raises enemy forward threat.
            {
                auto evalEnemyRation = [&](TilePoint supTile) {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W;
                    loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return MELEE; })};
                    auto pOurs = makePawn(BASE_ID + 10, enTile, 0, COST_TANK, false, false, 0, 0);
                    auto pEnArty = makePawn(BASE_ID + 11, artyMeet, MP_ARTY, COST_ARTY, true, false, 0, 0);
                    pEnArty.ammoByWeapon = {0, -1};
                    pEnArty.maxAmmoByWeapon = {MAX_AMMO, -1};
                    auto pEnSup = makePawn(BASE_ID + 12, supTile, MP_TANK, COST_HELI, true, false, 0, 0);
                    pEnSup.hasNativeWeapon = false;
                    pEnSup.supportsUnits = true;
                    pEnSup.autoRation = true;
                    loc->units = {pOurs, pEnArty, pEnSup};
                    loc->weaponSlots = [](int att, int def, int dist) -> std::array<double, 2> {
                        if (att == 1 && def == 0 && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R)
                            return {ARTY_DMG, 0.0};
                        return {0.0, 0.0};
                    };
                    loc->ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };
                    const auto know = BattlefieldKnowledge::forTest(W, H, {
                        makeKnown(enTile, 0, 0, MELEE, MELEE, true, true, false),
                        makeKnown(artyMeet, 1, MP_ARTY, ARTY_MIN_R, ARTY_MAX_R, true, false, false),
                        makeKnown(supTile, 1, MP_TANK, MELEE, MELEE, false, true, false),
                    });
                    const auto built = buildProb(static_cast<std::uint64_t>(BASE_ID + 20 + (mirrored ? 1 : 0)),
                        {{BASE_ID + 10, enTile}, {BASE_ID + 11, artyMeet}, {BASE_ID + 12, supTile}},
                        {{0, BASE_ID + 10, {makePosCand(0, enTile, enTile, COST_TANK)}}},
                        {NO_STOCK_ROW});
                    const auto field = makeEmptyField(W);
                    std::int64_t work = TEST_WORK;
                    loc->workLeft = &work;
                    const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const std::array<int, 1> ch{0};
                    return ev.evaluate(ch);
                };
                const auto sAdj = evalEnemyRation(apcMeet);
                const auto sFar = evalEnemyRation(mirror(W - 1, 0));
                if (!sAdj.valid || !sFar.valid || sAdj.worstEconomicValue >= sFar.worstEconomicValue)
                    return false;
            }
            return true;
        }

        bool checkLawAZPostShiftPolishAndHqCapture(bool mirrored)
        {
            static constexpr int W = 8, H = 4, MELEE = 1;
            static constexpr int BASE_ID = 8380;
            static constexpr double TANK_DMG = 60.0, ARTY_DMG = 75.0;
            const auto mirror = [mirrored](int x, int y) { return TilePoint{mirrored ? W - 1 - x : x, y}; };

            // Part 1: open enemy HQ capture is selected cleanly after a distant sector board shift (dirty-on == dirty-off).
            {
                const TilePoint mechOrig = mirror(1, 0), hqTile = mirror(2, 0);
                const TilePoint tankOrig = mirror(5, 3), tankFireFrom = mirror(6, 3), enTile = mirror(7, 3);
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W;
                loc->height = H;
                loc->grids = {makeGrid(W, H, [](int, int) { return MELEE; })};
                auto pMech = makePawn(BASE_ID + 0, mechOrig, MP_INF, COST_INF, false, false, 0, 0);
                pMech.capper = true;
                auto pTank = makePawn(BASE_ID + 1, tankOrig, MP_TANK, COST_TANK, false, false, 0, 0);
                auto pEn = makePawn(BASE_ID + 2, enTile, 0, COST_TANK, true, false, 0, 0);
                loc->units = {pMech, pTank, pEn};
                loc->weapon = [](int att, int def, int dist) {
                    return (att == 1 && def == 2 && dist == MELEE) ? TANK_DMG : 0.0;
                };
                loc->ownFire = [](int att, TilePoint, int def, double, double, std::array<int, 2>) -> OwnFireReport {
                    if (att == 1 && def == 2)
                        return {.damage = TANK_DMG, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                    return {};
                };
                KnownUnit kMech = makeKnown(mechOrig, 0, MP_INF, MELEE, MELEE, true, true, false);
                kMech.canCapture = true;
                kMech.captureRate = CAP_FULL;
                const auto know = BattlefieldKnowledge::forTest(W, H, {
                    kMech,
                    makeKnown(tankOrig, 0, MP_TANK, MELEE, MELEE, true, true, false),
                    makeKnown(enTile, 1, 0, MELEE, MELEE, true, true, false),
                });
                const std::vector<PropertyFacts> props{makeProp(hqTile.x, hqTile.y, 1, false, ObjectiveKind::Headquarters)};
                CandidateBundle mechWait = makePosCand(0, mechOrig, mechOrig, COST_INF);
                CandidateBundle mechCap = makePosCand(0, mechOrig, hqTile, COST_INF);
                mechCap.bundle.path = {mechOrig, hqTile};
                mechCap.bundle.components.push_back(captureComponent({
                    .income = {INC_CITY, INC_CITY}, .ownerBefore = OwnerSign::Enemy, .ownerAfter = OwnerSign::Ours,
                    .turnsUntilOwned = 1}));
                CandidateBundle tankWait = makePosCand(1, tankOrig, tankOrig, COST_TANK);
                CandidateBundle tankFire = makePosCand(1, tankOrig, tankFireFrom, COST_TANK);
                tankFire.bundle.path = {tankOrig, tankFireFrom};
                tankFire.bundle.components.push_back(fireComponent({
                    .targetUnitId = 2, .targetTile = enTile, .targetReplacementCost = COST_TANK,
                    .targetHpSteps = UNIT_HP_STEPS, .damageSteps = 6, .counterSteps = 0,
                    .targetRealHp = static_cast<double>(UNIT_HP_STEPS),
                    .isolated = {.damage = TANK_DMG, .counter = 0.0, .weapon = 0, .counterWeapon = -1}}));
                const auto built = buildProb(static_cast<std::uint64_t>(BASE_ID + (mirrored ? 1 : 0)),
                    {{BASE_ID + 0, mechOrig}, {BASE_ID + 1, tankOrig}, {BASE_ID + 2, enTile}},
                    {{0, BASE_ID + 0, {mechWait, mechCap}}, {1, BASE_ID + 1, {tankWait, tankFire}}},
                    {NO_STOCK_ROW, NO_STOCK_ROW});
                const auto field = makeEmptyField(W);
                std::int64_t workOn = TEST_WORK, workOff = TEST_WORK;
                loc->workLeft = &workOn;
                const ReplyBoard board = mkBoard(W, H, loc);
                const std::vector<int> start{0, 0};
                const auto resOn = optimizeUnifiedTeam(
                    *built.problem, know, field, props, *loc, board, start, start, 1, workOn, neutralHqFn(), zeroSlotsFn(),
                    nullptr, nullptr, {}, false);
                loc->workLeft = &workOff;
                const auto resOff = optimizeUnifiedTeam(
                    *built.problem, know, field, props, *loc, board, start, start, 1, workOff, neutralHqFn(), zeroSlotsFn(),
                    nullptr, nullptr, {}, true);
                if (!resOn.bestScore.valid || !resOff.bestScore.valid ||
                    resOn.bestTeam.size() != 2 || resOn.bestTeam[0] != 1 || resOn.bestTeam != resOff.bestTeam)
                    return false;
            }

            // Part 2: safe forward-coverage stay tile beats unnecessary corner retreat with identical E0 reply.
            {
                const TilePoint artyStay = mirror(3, 1), artyCorner = mirror(0, 3), enTile = mirror(6, 1);
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W;
                loc->height = H;
                loc->grids = {makeGrid(W, H, [](int, int) { return MELEE; })};
                loc->units = {
                    makePawn(BASE_ID + 10, artyStay, MP_ARTY, COST_ARTY, false, false, 0, 0),
                    makePawn(BASE_ID + 11, enTile, 0, COST_TANK, true, false, 0, 0),
                };
                loc->weapon = [](int att, int def, int dist) {
                    return (att == 0 && def == 1 && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R) ? ARTY_DMG : 0.0;
                };
                loc->ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };
                const auto know = BattlefieldKnowledge::forTest(W, H, {
                    makeKnown(artyStay, 0, MP_ARTY, ARTY_MIN_R, ARTY_MAX_R, true, false, false),
                    makeKnown(enTile, 1, 0, MELEE, MELEE, true, true, false),
                });
                CandidateBundle cRetreat = makePosCand(0, artyStay, artyCorner, COST_ARTY);
                CandidateBundle cStay = makePosCand(0, artyStay, artyStay, COST_ARTY);
                const auto built = buildProb(static_cast<std::uint64_t>(BASE_ID + 10 + (mirrored ? 1 : 0)),
                    {{BASE_ID + 10, artyStay}, {BASE_ID + 11, enTile}},
                    {{0, BASE_ID + 10, {cRetreat, cStay}}},
                    {NO_STOCK_ROW});
                const auto field = makeEmptyField(W);
                std::int64_t work = TEST_WORK;
                loc->workLeft = &work;
                const ReplyBoard board = mkBoard(W, H, loc);
                const std::vector<int> start{0};
                const auto res = optimizeUnifiedTeam(
                    *built.problem, know, field, {}, *loc, board, start, start, 1, work, neutralHqFn(), zeroSlotsFn(), nullptr);
                UnifiedTeamEvaluator ev(*built.problem, know, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                const std::array<int, 1> retreatCh{0};
                const auto sRetreat = ev.evaluate(retreatCh);
                if (!res.bestScore.valid || !sRetreat.valid || res.bestTeam.size() != 1 || res.bestTeam[0] != 1 ||
                    res.bestScore.worstEconomicValue <= sRetreat.worstEconomicValue)
                    return false;
            }
            return true;
        }

        std::string checkLawBATransportToLandStockContinuity(bool mirrored)
        {
            // Part 1: multi-seat ferry unloading 2 cappers onto a neutral-city island beats waiting on shore (no-context stock).
            static constexpr int W = 10, H = 4, SEA_MIN = 3, LAND_B_MIN = 6;
            static constexpr qint32 BASE_ID = 8410;
            const auto mx = [mirrored](int x) { return mirrored ? (W - 1 - x) : x; };
            {
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W; loc->height = H; loc->transporterRefresh = false;
                const auto landG = makeGrid(W, H, [&](int x, int) {
                    const int ux = mx(x);
                    return (ux < SEA_MIN || ux >= LAND_B_MIN) ? 1 : -1;
                });
                const auto seaG = makeGrid(W, H, [&](int x, int) {
                    const int ux = mx(x);
                    return (ux >= SEA_MIN - 1 && ux <= LAND_B_MIN) ? 1 : -1;
                });
                loc->grids = {landG, seaG};
                const TilePoint boatOrig{mx(SEA_MIN - 1), 1}, boatDest{mx(LAND_B_MIN), 1};
                const TilePoint inf1Orig{mx(1), 1}, inf2Orig{mx(2), 2};
                const TilePoint drop1{mx(LAND_B_MIN), 0}, drop2{mx(LAND_B_MIN), 2};
                auto pBoat = makePawn(BASE_ID + 0, boatOrig, MP_BOAT, COST_BOAT, false, false, 1, 1);
                pBoat.transportCapacity = true; pBoat.loadingPlace = 2; pBoat.hasNativeWeapon = false;
                pBoat.compatiblePassengerKis = {1, 2};
                auto pI1 = makePawn(BASE_ID + 1, inf1Orig, MP_INF, COST_INF, false, false, 0, 0);
                pI1.capper = true; pI1.unitType = 1;
                auto pI2 = makePawn(BASE_ID + 2, inf2Orig, MP_INF, COST_INF, false, false, 0, 0);
                pI2.capper = true; pI2.unitType = 1;
                loc->units = {pBoat, pI1, pI2};
                loc->defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc->weapon = [](int, int, int) { return 0.0; };
                loc->ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };
                KnownUnit kBoat = makeKnown(boatOrig, 0, MP_BOAT, 0, 0, false, false, false);
                KnownUnit kI1 = makeKnown(inf1Orig, 0, MP_INF, 1, 1, true, true, false);
                kI1.canCapture = true; kI1.captureRate = CAP_FULL;
                KnownUnit kI2 = makeKnown(inf2Orig, 0, MP_INF, 1, 1, true, true, false);
                kI2.canCapture = true; kI2.captureRate = CAP_FULL;
                const auto know = BattlefieldKnowledge::forTest(W, H, {kBoat, kI1, kI2});
                const std::vector<PropertyFacts> props{makeProp(mx(LAND_B_MIN + 2), 0, NO_OWNER),
                                                       makeProp(mx(LAND_B_MIN + 2), 2, NO_OWNER)};
                CandidateBundle bWait = makePosCand(0, boatOrig, boatOrig, COST_BOAT);
                CandidateBundle bUnload = makePosCand(0, boatOrig, boatDest, COST_BOAT);
                {
                    ServiceFacts u1; u1.serviceKind = ServiceActionKind::Unload; u1.cargoSlot = 0;
                    u1.cargoKnowledgeIndex = 1; u1.partnerUnitId = 1; u1.unloadTile = drop1;
                    bUnload.bundle.components.push_back(serviceComponent(u1));
                    ServiceFacts u2; u2.serviceKind = ServiceActionKind::Unload; u2.cargoSlot = 1;
                    u2.cargoKnowledgeIndex = 2; u2.partnerUnitId = 2; u2.unloadTile = drop2;
                    bUnload.bundle.components.push_back(serviceComponent(u2));
                }
                CandidateBundle i1Wait = makePosCand(1, inf1Orig, inf1Orig, COST_INF);
                CandidateBundle i1Load = makePosCand(1, inf1Orig, boatOrig, COST_INF);
                {
                    ServiceFacts l1; l1.serviceKind = ServiceActionKind::Load; l1.partnerUnitId = 0;
                    l1.partnerKnowledgeIndex = 0; l1.transportSlotsAvailable = 2;
                    i1Load.bundle.components.push_back(serviceComponent(l1));
                }
                CandidateBundle i2Wait = makePosCand(2, inf2Orig, inf2Orig, COST_INF);
                CandidateBundle i2Load = makePosCand(2, inf2Orig, boatOrig, COST_INF);
                {
                    ServiceFacts l2; l2.serviceKind = ServiceActionKind::Load; l2.partnerUnitId = 0;
                    l2.partnerKnowledgeIndex = 0; l2.transportSlotsAvailable = 2;
                    i2Load.bundle.components.push_back(serviceComponent(l2));
                }
                const auto built = buildProb(static_cast<std::uint64_t>(BASE_ID + (mirrored ? 1 : 0)),
                    {{BASE_ID + 0, boatOrig}, {BASE_ID + 1, inf1Orig}, {BASE_ID + 2, inf2Orig}},
                    {{0, BASE_ID + 0, {bWait, bUnload}}, {1, BASE_ID + 1, {i1Wait, i1Load}}, {2, BASE_ID + 2, {i2Wait, i2Load}}},
                    {NO_STOCK_ROW, NO_STOCK_ROW, NO_STOCK_ROW});
                const auto field = makeEmptyField(W);
                std::int64_t work = TEST_WORK; loc->workLeft = &work;
                const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, know, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                const UnifiedTeamScore sWait = ev.evaluate(std::array<int, 3>{0, 0, 0});
                const UnifiedTeamScore sDrop = ev.evaluate(std::array<int, 3>{1, 1, 1});
                if (!sWait.valid || !sDrop.valid || sDrop.worstEconomicValue <= sWait.worstEconomicValue)
                {
                    return "P1(m=" + std::to_string(mirrored) + " wv=" + std::to_string(sWait.valid) +
                        " dv=" + std::to_string(sDrop.valid) + " w=" + std::to_string(sWait.worstEconomicValue) +
                        " d=" + std::to_string(sDrop.worstEconomicValue) + " wSt=" + std::to_string(sWait.postReplyStock) +
                        " dSt=" + std::to_string(sDrop.postReplyStock) + " wTr=" + std::to_string(sWait.transportValue) +
                        " dTr=" + std::to_string(sDrop.transportValue) + ")";
                }
            }
            // Part 2: justified same-island fast-ferry beats walking on foot, while no-op load+unload onto origin loses.
            {
                static constexpr int W_ISL = 12, H_ISL = 3;
                const auto mx2 = [mirrored](int x) { return mirrored ? (W_ISL - 1 - x) : x; };
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W_ISL; loc->height = H_ISL; loc->transporterRefresh = false;
                loc->grids = {makeGrid(W_ISL, H_ISL, [](int, int) { return 1; })};
                const TilePoint trOrig{mx2(1), 1}, capOrig{mx2(0), 1}, dropFwd{mx2(7), 1}, cityTile{mx2(8), 1};
                auto pTr = makePawn(BASE_ID + 20, trOrig, MP_TANK, COST_HELI, false, false, 0, 0);
                pTr.transportCapacity = true; pTr.loadingPlace = 1; pTr.hasNativeWeapon = false;
                pTr.compatiblePassengerKis = {1};
                auto pCap = makePawn(BASE_ID + 21, capOrig, MP_INF, COST_INF, false, false, 0, 0);
                pCap.capper = true; pCap.unitType = 1;
                loc->units = {pTr, pCap};
                loc->defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc->weapon = [](int, int, int) { return 0.0; };
                loc->ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };
                KnownUnit kTr = makeKnown(trOrig, 0, MP_TANK, 0, 0, false, false, false);
                KnownUnit kCap = makeKnown(capOrig, 0, MP_INF, 1, 1, true, true, false);
                kCap.canCapture = true; kCap.captureRate = CAP_FULL;
                const auto know = BattlefieldKnowledge::forTest(W_ISL, H_ISL, {kTr, kCap});
                const std::vector<PropertyFacts> props{makeProp(cityTile.x, cityTile.y, NO_OWNER)};
                CandidateBundle tWait = makePosCand(0, trOrig, trOrig, COST_HELI);
                CandidateBundle tNoop = makePosCand(0, trOrig, trOrig, COST_HELI);
                {
                    ServiceFacts u; u.serviceKind = ServiceActionKind::Unload; u.cargoSlot = 0;
                    u.cargoKnowledgeIndex = 1; u.partnerUnitId = 1; u.unloadTile = capOrig;
                    tNoop.bundle.components.push_back(serviceComponent(u));
                }
                CandidateBundle tBoost = makePosCand(0, trOrig, TilePoint{mx2(6), 1}, COST_HELI);
                {
                    ServiceFacts u; u.serviceKind = ServiceActionKind::Unload; u.cargoSlot = 0;
                    u.cargoKnowledgeIndex = 1; u.partnerUnitId = 1; u.unloadTile = dropFwd;
                    tBoost.bundle.components.push_back(serviceComponent(u));
                }
                CandidateBundle cWalk = makePosCand(1, capOrig, TilePoint{mx2(3), 1}, COST_INF);
                CandidateBundle cLoad = makePosCand(1, capOrig, trOrig, COST_INF);
                {
                    ServiceFacts l; l.serviceKind = ServiceActionKind::Load; l.partnerUnitId = 0;
                    l.partnerKnowledgeIndex = 0; l.transportSlotsAvailable = 1;
                    cLoad.bundle.components.push_back(serviceComponent(l));
                }
                const auto built = buildProb(static_cast<std::uint64_t>(BASE_ID + 20 + (mirrored ? 1 : 0)),
                    {{BASE_ID + 20, trOrig}, {BASE_ID + 21, capOrig}},
                    {{0, BASE_ID + 20, {tWait, tNoop, tBoost}}, {1, BASE_ID + 21, {cWalk, cLoad}}},
                    {NO_STOCK_ROW, NO_STOCK_ROW});
                const auto field = makeEmptyField(W_ISL);
                std::int64_t work = TEST_WORK; loc->workLeft = &work;
                const ReplyBoard board = mkBoard(W_ISL, H_ISL, loc);
                UnifiedTeamEvaluator ev(*built.problem, know, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                const UnifiedTeamScore sWalk = ev.evaluate(std::array<int, 2>{0, 0});
                const UnifiedTeamScore sNoop = ev.evaluate(std::array<int, 2>{1, 1});
                const UnifiedTeamScore sBoost = ev.evaluate(std::array<int, 2>{2, 1});
                if (!sWalk.valid || !sNoop.valid || !sBoost.valid ||
                    sBoost.worstEconomicValue <= sWalk.worstEconomicValue ||
                    sBoost.worstEconomicValue <= sNoop.worstEconomicValue)
                {
                    return "P2(m=" + std::to_string(mirrored) + " w=" + std::to_string(sWalk.worstEconomicValue) +
                        " n=" + std::to_string(sNoop.worstEconomicValue) + " b=" + std::to_string(sBoost.worstEconomicValue) +
                        " wSt=" + std::to_string(sWalk.postReplyStock) + " bSt=" + std::to_string(sBoost.postReplyStock) +
                        " wTr=" + std::to_string(sWalk.transportValue) + " bTr=" + std::to_string(sBoost.transportValue) + ")";
                }
            }
            return {};
        }

        std::string checkLawBBCombatSeaFerryAndConvoyPooling(bool mirrored)
        {
            static constexpr int W = 12, H = 4, SEA_MIN = 3, LAND_B_MIN = 7;
            static constexpr qint32 BASE_ID = 8440;
            static constexpr double DMG_HALF = 55.0, DMG_LETHAL = 110.0;
            const auto mx = [mirrored](int x) { return mirrored ? (W - 1 - x) : x; };
            const auto evalConvoy = [&](bool secondLander, bool immediateSuicide, bool doUnload) -> UnifiedTeamScore {
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W; loc->height = H; loc->transporterRefresh = true;
                const auto landG = makeGrid(W, H, [&](int x, int) {
                    const int ux = mx(x);
                    return (ux < SEA_MIN || ux >= LAND_B_MIN) ? 1 : -1;
                });
                const auto seaG = makeGrid(W, H, [&](int x, int) {
                    const int ux = mx(x);
                    return (ux >= SEA_MIN - 1 && ux <= LAND_B_MIN) ? 1 : -1;
                });
                loc->grids = {landG, seaG};
                const TilePoint l1Pos = immediateSuicide ? TilePoint{mx(LAND_B_MIN - 1), 1} : TilePoint{mx(SEA_MIN + 2), 1};
                const TilePoint l2Pos{mx(SEA_MIN + 2), 2};
                const TilePoint guardPos{mx(LAND_B_MIN + 1), 1};
                const TilePoint guard2Pos{mx(LAND_B_MIN + 1), 2};
                const TilePoint dropTile{mx(LAND_B_MIN), 1};
                auto pL1 = makePawn(BASE_ID + 0, l1Pos, MP_TANK, COST_LANDER, false, false, 1, 1);
                pL1.transportCapacity = true; pL1.loadingPlace = 2; pL1.hasNativeWeapon = false;
                pL1.loadedUnitCount = 1; pL1.loadedCargoKis = {1}; pL1.loadedCargoCost = COST_HTANK;
                pL1.compatiblePassengerKis = {1};
                auto pT1 = makePawn(BASE_ID + 1, l1Pos, MP_TANK, COST_HTANK, false, false, 0, 0);
                pT1.present = false; pT1.unitType = 1; pT1.carrierKnowledgeIndex = 0; pT1.cargoSlotIndex = 0;
                auto pGuard = makePawn(BASE_ID + 2, guardPos, MP_TANK, COST_HTANK, true, false, 0, 0);
                pGuard.unitType = 1;
                auto pGuard2 = makePawn(BASE_ID + 5, guard2Pos, MP_TANK, COST_HTANK, true, false, 0, 0);
                pGuard2.unitType = 1;
                loc->units = {pL1, pT1, pGuard, pGuard2};
                KnownUnit kT1 = makeKnown(l1Pos, 0, MP_TANK, 1, 1, true, true, false);
                kT1.carrier = 0;
                std::vector<KnownUnit> knowns{
                    makeKnown(l1Pos, 0, MP_TANK, 0, 0, false, false, false),
                    kT1,
                    makeKnown(guardPos, 1, MP_TANK, 1, 1, true, true, false),
                    makeKnown(guard2Pos, 1, MP_TANK, 1, 1, true, true, false),
                };
                std::vector<KnownUnitLink> links{
                    {BASE_ID + 0, l1Pos}, {NO_UNIT, INVALID_TILE}, {BASE_ID + 2, guardPos}, {BASE_ID + 5, guard2Pos}};
                std::vector<AssignmentActor> actors;
                std::vector<std::int32_t> stockRows;
                CandidateBundle cWait = makePosCand(0, l1Pos, l1Pos, COST_LANDER);
                std::vector<CandidateBundle> l1Cands{cWait};
                if (immediateSuicide)
                {
                    CandidateBundle cUnl = makePosCand(0, l1Pos, l1Pos, COST_LANDER);
                    ServiceFacts u; u.serviceKind = ServiceActionKind::Unload; u.cargoSlot = 0;
                    u.cargoKnowledgeIndex = 1; u.partnerUnitId = NO_UNIT; u.unloadTile = dropTile;
                    cUnl.bundle.components.push_back(serviceComponent(u));
                    l1Cands.push_back(cUnl);
                }
                actors.push_back({0, BASE_ID + 0, l1Cands});
                stockRows.push_back(NO_STOCK_ROW);
                if (secondLander)
                {
                    auto pL2 = makePawn(BASE_ID + 3, l2Pos, MP_TANK, COST_LANDER, false, false, 1, 1);
                    pL2.transportCapacity = true; pL2.loadingPlace = 2; pL2.hasNativeWeapon = false;
                    pL2.loadedUnitCount = 1; pL2.loadedCargoKis = {5}; pL2.loadedCargoCost = COST_HTANK;
                    pL2.compatiblePassengerKis = {5};
                    auto pT2 = makePawn(BASE_ID + 4, l2Pos, MP_TANK, COST_HTANK, false, false, 0, 0);
                    pT2.present = false; pT2.unitType = 1; pT2.carrierKnowledgeIndex = 4; pT2.cargoSlotIndex = 0;
                    loc->units.push_back(pL2);
                    loc->units.push_back(pT2);
                    knowns.push_back(makeKnown(l2Pos, 0, MP_TANK, 0, 0, false, false, false));
                    KnownUnit kT2 = makeKnown(l2Pos, 0, MP_TANK, 1, 1, true, true, false);
                    kT2.carrier = 4;
                    knowns.push_back(kT2);
                    links.push_back({BASE_ID + 3, l2Pos});
                    links.push_back({NO_UNIT, INVALID_TILE});
                    actors.push_back({4, BASE_ID + 3, {makePosCand(4, l2Pos, l2Pos, COST_LANDER)}});
                    stockRows.push_back(NO_STOCK_ROW);
                }
                loc->defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc->weapon = [immediateSuicide](int a, int d, int dist) {
                    if (dist != 1) return 0.0;
                    if ((a == 1 || a == 5) && (d == 2 || d == 3)) return DMG_HALF;
                    if ((a == 2 || a == 3) && (d == 1 || d == 5)) return immediateSuicide ? DMG_LETHAL : DMG_HALF;
                    return 0.0;
                };
                loc->ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };
                const auto know = BattlefieldKnowledge::forTest(W, H, knowns);
                const auto built = buildProb(
                    static_cast<std::uint64_t>(BASE_ID + (mirrored ? 1 : 0) + (secondLander ? 2 : 0) + (immediateSuicide ? 4 : 0)),
                    links, actors, stockRows);
                if (!built.problem.has_value())
                    return {};
                const auto field = makeEmptyField(W);
                std::int64_t work = TEST_WORK; loc->workLeft = &work;
                const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, know, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                std::vector<int> choices(actors.size(), 0);
                if (doUnload)
                    choices[0] = 1;
                return ev.evaluate(choices);
            };
            const UnifiedTeamScore sSingle = evalConvoy(false, false, false);
            const UnifiedTeamScore sConvoy = evalConvoy(true, false, false);
            const UnifiedTeamScore sStay = evalConvoy(false, true, false);
            const UnifiedTeamScore sSuicide = evalConvoy(false, true, true);
            if (!sSingle.valid || !sConvoy.valid || !sStay.valid || !sSuicide.valid ||
                sConvoy.transportValue <= sSingle.transportValue ||
                sSuicide.worstEconomicValue >= sStay.worstEconomicValue)
            {
                return "BB(m=" + std::to_string(mirrored) + " tr1=" + std::to_string(sSingle.transportValue) +
                    " tr2=" + std::to_string(sConvoy.transportValue) + " stay=" + std::to_string(sStay.worstEconomicValue) +
                    " sui=" + std::to_string(sSuicide.worstEconomicValue) + ")";
            }
            return {};
        }

        bool checkLawBCMoveAndFireIndirectChase(bool enemyMirror)
        {
            static constexpr int W = 20, H = 5, BS_OUT_X = 1, BS_IN_X = 4, EN_X = 13, ROW = 2;
            static constexpr int MP_BSHIP = 5, MP_SHIP = 6;
            static constexpr MilliFunds COST_CRUISER = 18'000'000;
            static constexpr double BS_DMG = 95.0, EN_DMG = 5.0;
            static constexpr qint32 ID_BS = 8461, ID_EN = 8462;
            const auto evalAt = [&](int bsX) -> MilliFunds {
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W; loc->height = H;
                loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                const qint32 attOwner = enemyMirror ? 1 : 0;
                const qint32 defOwner = enemyMirror ? 0 : 1;
                loc->units = {
                    makePawn(ID_BS, {bsX, ROW}, MP_BSHIP, COST_BSHIP, enemyMirror, false, 0, 0),
                    makePawn(ID_EN, {EN_X, ROW}, MP_SHIP, COST_CRUISER, !enemyMirror, false, 0, 0),
                };
                loc->defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                loc->weapon = [](int att, int def, int dist) {
                    if (att == 0 && def == 1 && dist >= BSHIP_MIN_R && dist <= BSHIP_MAX_R)
                        return BS_DMG;
                    return (att == 1 && def == 0 && dist == 1) ? EN_DMG : 0.0;
                };
                loc->ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };
                const auto know = BattlefieldKnowledge::forTest(W, H, {
                    makeKnown({bsX, ROW}, attOwner, MP_BSHIP, BSHIP_MIN_R, BSHIP_MAX_R, true, true, false),
                    makeKnown({EN_X, ROW}, defOwner, MP_SHIP, 1, 1, true, true, false),
                });
                const std::vector<KnownUnitLink> links{{ID_BS, {bsX, ROW}}, {ID_EN, {EN_X, ROW}}};
                const std::uint64_t sess = static_cast<std::uint64_t>(ID_BS + (enemyMirror ? 10 : 0) + bsX);
                const auto built = !enemyMirror
                    ? buildProb(sess, links, {{0, ID_BS, {makePosCand(0, {bsX, ROW}, {bsX, ROW}, COST_BSHIP)}}}, {NO_STOCK_ROW})
                    : buildProb(sess, links, {{1, ID_EN, {makePosCand(1, {EN_X, ROW}, {EN_X, ROW}, COST_CRUISER)}}}, {NO_STOCK_ROW});
                const auto field = makeEmptyField(W);
                std::int64_t work = TEST_WORK; loc->workLeft = &work;
                const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, know, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                return ev.evaluate(std::array<int, 1>{0}).forwardCoverage;
            };
            const MilliFunds vOut = evalAt(BS_OUT_X);
            const MilliFunds vIn = evalAt(BS_IN_X);
            return !enemyMirror ? (vIn > vOut && vIn > 0) : (vIn < vOut && vIn < 0);
        }

        std::string checkLawBDForwardProductionSiteSurplus(bool enemySide)
        {
            static constexpr int W = 15, H = 6, SEA1_MIN = 4, SEA1_MAX = 5, SEA2_MIN = 9, SEA2_MAX = 11;
            static constexpr int UNIT_TYPE_GROUND = 1, UNIT_TYPE_AIR = 2, UNIT_TYPE_NAVAL = 16;
            static constexpr MilliFunds FUNDS_BD = 10'000'000, INC_BD = 8'000'000;
            static constexpr double TANK_DMG = 55.0, TANK_VS_INF = 75.0, INF_VS_TANK = 5.0;
            const auto mkGrid = [](int w, int h, const std::function<bool(int, int)> & passable) {
                return makeGrid(w, h, [&](int x, int y) { return passable(x, y) ? 1 : -1; });
            };
            const TeamSide side = enemySide ? TeamSide::Enemy : TeamSide::Own;
            const OwnerSign sideOwner = enemySide ? OwnerSign::Enemy : OwnerSign::Ours;
            // (1) Forward neutral Port on a 3-island W=15 channel earns strictly positive surplus.
            {
                ProductionModelInput in;
                in.planWorkBudget = TEST_WORK;
                in.computeEnemySiteSurpluses = enemySide;
                in.width = W; in.height = H; in.horizonTurns = HORIZON_STD;
                in.currentFunds = FUNDS_BD; in.nextTurnIncome = INC_BD;
                in.grids = {
                    mkGrid(W, H, [](int x, int y) {
                        return y > 0 && (x < SEA1_MIN || (x > SEA1_MAX && x < SEA2_MIN) || x > SEA2_MAX);
                    }),
                    mkGrid(W, H, [](int x, int y) {
                        return y == 0 || (x >= SEA1_MIN && x <= SEA1_MAX) || (x >= SEA2_MIN && x <= SEA2_MAX) ||
                            (x == 3 && y == 3) || (x == 8 && y == 3) || (x == 12 && y == 3);
                    }),
                };
                ProductionUnitTemplate infT = makeAvTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF, 1, 1, -1, true, true, {TANK_DMG, INF_VS_TANK, 0.0});
                infT.gridId = 0; infT.captureRate = CAP_FULL; infT.unitType = UNIT_TYPE_GROUND;
                ProductionUnitTemplate tankT = makeAvTmpl(QStringLiteral("LIGHT_TANK"), COST_TANK, MP_TANK, 1, 1, 9, true, false, {TANK_VS_INF, TANK_DMG, 0.0});
                tankT.gridId = 0; tankT.unitType = UNIT_TYPE_GROUND;
                ProductionUnitTemplate boatT;
                boatT.unitId = QStringLiteral("BLACK_BOAT"); boatT.cost = COST_BOAT; boatT.movementPoints = MP_BOAT;
                boatT.isTransporter = true; boatT.loadingPlace = 2; boatT.gridId = 1; boatT.unitType = UNIT_TYPE_NAVAL;
                boatT.hasExplicitTransportList = true; boatT.transportableTemplateIndices = {0};
                in.templates = {infT, tankT, boatT};
                in.sites = {
                    {.tile = {0, 2}, .owner = sideOwner, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1}, .ownerAvailableFunds = FUNDS_BD, .ownerIncome = INC_BD},
                    {.tile = {3, 3}, .owner = sideOwner, .buildingId = QStringLiteral("HARBOUR"), .buildableTemplateIndices = {2}, .ownerAvailableFunds = FUNDS_BD, .ownerIncome = INC_BD},
                    {.tile = {8, 3}, .owner = OwnerSign::Neutral, .buildingId = QStringLiteral("HARBOUR"), .buildableTemplateIndices = {2}},
                };
                if (!enemySide)
                {
                    in.friendlyPassengers.push_back({.tile = {6, 2}, .gridId = 0, .movementPoints = MP_INF, .canCapture = true, .captureRate = CAP_FULL, .templateIndex = 0});
                }
                else
                {
                    ProductionEnemyUnit ePass;
                    ePass.tile = {6, 2}; ePass.gridId = 0; ePass.replacementCost = COST_INF;
                    ePass.hp = static_cast<double>(UNIT_HP_STEPS); ePass.movementPoints = MP_INF;
                    ePass.canMoveAndFire = true; ePass.canCapture = true; ePass.captureRate = CAP_FULL;
                    ePass.unitType = UNIT_TYPE_GROUND; ePass.templateIndex = 0;
                    in.enemies.push_back(ePass);
                }
                for (const TilePoint p : {TilePoint{8, 3}, TilePoint{12, 2}, TilePoint{13, 2}, TilePoint{13, 4}})
                    in.properties.push_back({.tile = p, .income = INC_CITY, .owner = OwnerSign::Neutral});
                const UnifiedProductionModel mdl(in);
                const MilliFunds s1 = mdl.siteCaptureProductionSurplus({8, 3}, 1, HORIZON_STD, side);
                if (s1 <= 0)
                    return "BD1(e=" + std::to_string(enemySide) + " s1=" + std::to_string(s1) + ")";
            }
            // (2) Forward neutral Airbase / modded transport site unlocking an impassable chasm earns strictly positive surplus.
            {
                static constexpr int WA = 14, HA = 3, CHASM_MIN = 7, CHASM_MAX = 10;
                ProductionModelInput in;
                in.planWorkBudget = TEST_WORK;
                in.computeEnemySiteSurpluses = enemySide;
                in.width = WA; in.height = HA; in.horizonTurns = HORIZON_STD;
                in.currentFunds = FUNDS_BD; in.nextTurnIncome = INC_BD;
                in.grids = {
                    mkGrid(WA, HA, [](int x, int) { return x < CHASM_MIN || x > CHASM_MAX; }),
                    mkGrid(WA, HA, [](int, int) { return true; }),
                };
                ProductionUnitTemplate infT = makeAvTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF, 1, 1, -1, true, true, {TANK_DMG, 0.0});
                infT.gridId = 0; infT.captureRate = CAP_FULL; infT.unitType = UNIT_TYPE_GROUND;
                ProductionUnitTemplate airTr;
                airTr.unitId = QStringLiteral("MOD_AIR_CARRIER"); airTr.cost = COST_HELI; airTr.movementPoints = MP_HELI;
                airTr.isTransporter = true; airTr.loadingPlace = 1; airTr.gridId = 1; airTr.unitType = UNIT_TYPE_AIR;
                airTr.hasExplicitTransportList = true; airTr.transportableTemplateIndices = {0};
                in.templates = {infT, airTr};
                in.sites = {
                    {.tile = {0, 1}, .owner = sideOwner, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}, .ownerAvailableFunds = FUNDS_BD, .ownerIncome = INC_BD},
                    {.tile = {6, 1}, .owner = OwnerSign::Neutral, .buildingId = QStringLiteral("MOD_SKYPORT"), .buildableTemplateIndices = {1}},
                };
                if (!enemySide)
                {
                    in.friendlyPassengers.push_back({.tile = {5, 1}, .gridId = 0, .movementPoints = MP_INF, .canCapture = true, .captureRate = CAP_FULL, .templateIndex = 0});
                }
                else
                {
                    ProductionEnemyUnit ePass;
                    ePass.tile = {5, 1}; ePass.gridId = 0; ePass.replacementCost = COST_INF;
                    ePass.hp = static_cast<double>(UNIT_HP_STEPS); ePass.movementPoints = MP_INF;
                    ePass.canMoveAndFire = true; ePass.canCapture = true; ePass.captureRate = CAP_FULL;
                    ePass.unitType = UNIT_TYPE_GROUND; ePass.templateIndex = 0;
                    in.enemies.push_back(ePass);
                }
                for (const TilePoint p : {TilePoint{6, 1}, TilePoint{11, 1}, TilePoint{12, 0}, TilePoint{12, 2}, TilePoint{13, 1}})
                    in.properties.push_back({.tile = p, .income = INC_CITY, .owner = OwnerSign::Neutral});
                const UnifiedProductionModel mdl(in);
                const MilliFunds s2 = mdl.siteCaptureProductionSurplus({6, 1}, 1, HORIZON_STD, side);
                if (s2 <= 0)
                    return "BD2(e=" + std::to_string(enemySide) + " s2=" + std::to_string(s2) + ")";
            }
            return {};
        }

        bool checkLawBEOffenseAwareSafeE0Dodge(bool mirrored)
        {
            static constexpr int W = 12, H = 5, MP_MISSILE = 4, MP_BOMBER = 7, MP_FIGHTER = 9;
            static constexpr int MISSILE_MIN_R = 3, MISSILE_MAX_R = 5;
            static constexpr MilliFunds COST_MISSILE = 12'000'000, COST_AIR = 22'000'000;
            static constexpr double KILL_DMG = 105.0, BOMBER_VS_TANK = 105.0;
            static constexpr qint32 BASE_ID = 8470;
            const auto mx = [mirrored](int x) { return mirrored ? (W - 1 - x) : x; };
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W; loc->height = H;
            loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
            const TilePoint mPos{mx(2), 2}, tPos{mx(1), 4}, bPos{mx(5), 2}, fPos{mx(5), 0};
            auto pM = makePawn(BASE_ID + 0, mPos, MP_MISSILE, COST_MISSILE, false, false, 0, 0);
            auto pT = makePawn(BASE_ID + 1, tPos, MP_TANK, COST_HTANK, false, false, 0, 0);
            auto pB = makePawn(BASE_ID + 2, bPos, MP_BOMBER, COST_AIR, true, false, 0, 0);
            auto pF = makePawn(BASE_ID + 3, fPos, MP_FIGHTER, COST_AIR, true, false, 0, 0);
            loc->units = {pM, pT, pB, pF};
            loc->defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
            loc->weapon = [](int a, int d, int dist) {
                if (a == 0 && (d == 2 || d == 3) && dist >= MISSILE_MIN_R && dist <= MISSILE_MAX_R)
                    return KILL_DMG;
                if (a == 2 && (d == 0 || d == 1) && dist == 1)
                    return BOMBER_VS_TANK;
                return 0.0;
            };
            loc->ownFire = [](int a, TilePoint, int d, double, double, std::array<int, 2>) {
                if (a == 0 && (d == 2 || d == 3))
                    return OwnFireReport{.damage = KILL_DMG, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                return OwnFireReport{};
            };
            const auto know = BattlefieldKnowledge::forTest(W, H, {
                makeKnown(mPos, 0, MP_MISSILE, MISSILE_MIN_R, MISSILE_MAX_R, true, false, false),
                makeKnown(tPos, 0, MP_TANK, 1, 1, true, true, false),
                makeKnown(bPos, 1, MP_BOMBER, 1, 1, true, true, false),
                makeKnown(fPos, 1, MP_FIGHTER, 1, 1, true, true, false),
            });
            auto makeKill = [&](int targetKi) {
                CandidateBundle c = makePosCand(0, mPos, mPos, COST_MISSILE);
                c.bundle.components.push_back(fireComponent(FireFacts{
                    .targetUnitId = targetKi, .targetTile = targetKi == 2 ? bPos : fPos,
                    .targetReplacementCost = COST_AIR,
                    .targetHpSteps = UNIT_HP_STEPS, .damageSteps = UNIT_HP_STEPS, .counterSteps = 0,
                    .targetRealHp = static_cast<double>(UNIT_HP_STEPS),
                    .isolated = {.damage = KILL_DMG, .counter = 0.0, .weapon = 0, .counterWeapon = -1}}));
                return c;
            };
            const auto built = buildProb(static_cast<std::uint64_t>(BASE_ID + (mirrored ? 1 : 0)),
                {{BASE_ID + 0, mPos}, {BASE_ID + 1, tPos}, {BASE_ID + 2, bPos}, {BASE_ID + 3, fPos}},
                {{0, BASE_ID + 0, {makePosCand(0, mPos, mPos, COST_MISSILE), makeKill(2), makeKill(3)}},
                 {1, BASE_ID + 1, {makePosCand(1, tPos, tPos, COST_HTANK)}}},
                {NO_STOCK_ROW, NO_STOCK_ROW});
            if (!built.problem.has_value())
                return false;
            const auto field = makeEmptyField(W);
            std::int64_t work = TEST_WORK; loc->workLeft = &work;
            const ReplyBoard board = mkBoard(W, H, loc);
            UnifiedTeamEvaluator ev(*built.problem, know, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            const UnifiedTeamScore sKillBomber = ev.evaluate(std::array<int, 2>{1, 0});
            const UnifiedTeamScore sKillFighter = ev.evaluate(std::array<int, 2>{2, 0});
            return sKillBomber.valid && sKillFighter.valid &&
                sKillBomber.worstEconomicValue > sKillFighter.worstEconomicValue;
        }

        std::string checkLawBFUniversalCounterSaturationAndIntraWaveDeterrence()
        {
            static constexpr int W = 16, H = 14, MP_FLAK = 6, MP_BOMBER = 7, MP_KHELI = 6;
            static constexpr int UNIT_TYPE_GROUND = 1, UNIT_TYPE_AIR = 2;
            static constexpr MilliFunds COST_FLAK = 8'000'000, COST_KHELI = 9'000'000, COST_BOMBER = 22'000'000;
            static constexpr MilliFunds FUNDS_BF = 30'000'000, INC_BF = 15'000'000;
            static constexpr double TANK_VS_INF = 75.0, TANK_VS_TANK = 55.0, INF_VS_TANK = 5.0;
            static constexpr double MD_VS_TANK = 85.0, TANK_VS_MD = 15.0, MD_VS_INF = 105.0;
            static constexpr double FLAK_VS_AIR = 120.0, FLAK_VS_INF = 105.0, FLAK_VS_TANK = 25.0, TANK_VS_FLAK = 65.0;
            static constexpr double KHELI_VS_TANK = 55.0, KHELI_VS_INF = 75.0, KHELI_VS_MD = 25.0, KHELI_VS_FLAK = 25.0;
            static constexpr double BOMBER_VS_GROUND = 105.0;

            ProductionModelInput inp;
            inp.planWorkBudget = TEST_WORK;
            inp.width = W; inp.height = H; inp.horizonTurns = HORIZON_STD;
            inp.currentFunds = FUNDS_BF; inp.nextTurnIncome = INC_BF;
            inp.grids = {makeGrid(W, H, [](int, int) { return 1; })};
            // Templates: 0=INF, 1=LIGHT_TANK, 2=FLAK, 3=MD_TANK, 4=K_HELI, 5=BOMBER
            ProductionUnitTemplate tInf = makeAvTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF, 1, 1, -1, true, true,
                                                     {TANK_VS_TANK, INF_VS_TANK, INF_VS_TANK, 1.0, 7.0, 0.0});
            tInf.gridId = 0; tInf.captureRate = CAP_FULL; tInf.unitType = UNIT_TYPE_GROUND;
            ProductionUnitTemplate tTank = makeAvTmpl(QStringLiteral("LIGHT_TANK"), COST_TANK, MP_TANK, 1, 1, 9, true, false,
                                                      {TANK_VS_INF, TANK_VS_TANK, TANK_VS_FLAK, TANK_VS_MD, 10.0, 0.0});
            tTank.gridId = 0; tTank.unitType = UNIT_TYPE_GROUND;
            ProductionUnitTemplate tFlak = makeAvTmpl(QStringLiteral("FLAK"), COST_FLAK, MP_FLAK, 1, 1, 9, true, false,
                                                      {FLAK_VS_INF, FLAK_VS_TANK, TANK_VS_TANK, 10.0, FLAK_VS_AIR, FLAK_VS_AIR});
            tFlak.gridId = 0; tFlak.unitType = UNIT_TYPE_GROUND;
            ProductionUnitTemplate tMd = makeAvTmpl(QStringLiteral("MD_TANK"), COST_HTANK, MP_HTANK, 1, 1, 8, true, false,
                                                    {MD_VS_INF, MD_VS_TANK, MD_VS_TANK, TANK_VS_TANK, 12.0, 0.0});
            tMd.gridId = 0; tMd.unitType = UNIT_TYPE_GROUND;
            ProductionUnitTemplate tHeli = makeAvTmpl(QStringLiteral("K_HELI"), COST_KHELI, MP_KHELI, 1, 1, 6, true, false,
                                                      {KHELI_VS_INF, KHELI_VS_TANK, KHELI_VS_FLAK, KHELI_VS_MD, 65.0, 0.0});
            tHeli.gridId = 0; tHeli.unitType = UNIT_TYPE_AIR; tHeli.bypassesGroundDefense = true;
            ProductionUnitTemplate tBmb = makeAvTmpl(QStringLiteral("BOMBER"), COST_BOMBER, MP_BOMBER, 1, 1, 9, true, false,
                                                     {BOMBER_VS_GROUND, BOMBER_VS_GROUND, BOMBER_VS_GROUND, BOMBER_VS_GROUND, 0.0, 0.0});
            tBmb.gridId = 0; tBmb.unitType = UNIT_TYPE_AIR; tBmb.bypassesGroundDefense = true;
            inp.templates = {tInf, tTank, tFlak, tMd, tHeli, tBmb};

            // 2 clustered K_HELIs + 2 enemy LIGHT_TANKs + Enemy Airport (BOMBER): 1 FLAK covers the copters and deters
            // the Airport's Bomber within the same wave, unlocking MD_TANK against the enemy Light Tanks instead of 2x FLAK.
            const std::array<int, 4> enTmpls{4, 4, 1, 1};
            const std::array<TilePoint, 4> enPos{TilePoint{5, 8}, TilePoint{6, 8}, TilePoint{9, 8}, TilePoint{10, 8}};
            for (std::size_t ei = 0; ei < enTmpls.size(); ++ei)
            {
                const auto & et = inp.templates[static_cast<std::size_t>(enTmpls[ei])];
                ProductionEnemyUnit eu;
                eu.tile = enPos[ei];
                eu.gridId = 0;
                eu.replacementCost = et.cost;
                eu.hp = static_cast<double>(UNIT_HP_STEPS);
                eu.movementPoints = et.movementPoints;
                eu.canMoveAndFire = et.canMoveAndFire;
                eu.canCapture = et.canCapture;
                eu.captureRate = et.captureRate;
                eu.bypassesGroundScreen = et.bypassesGroundDefense;
                eu.unitType = et.unitType;
                eu.templateIndex = enTmpls[ei];
                inp.enemies.push_back(eu);
            }
            for (std::size_t ti = 0; ti < inp.templates.size(); ++ti)
            {
                auto & t = inp.templates[ti];
                t.baseDamageVsEnemy.resize(enTmpls.size());
                t.returnDamageFromEnemy.resize(enTmpls.size());
                t.enemyFirstStrikeVsMe.resize(enTmpls.size());
                t.counterDamageWhenStruck.resize(enTmpls.size());
                for (std::size_t ei = 0; ei < enTmpls.size(); ++ei)
                {
                    const auto eti = static_cast<std::size_t>(enTmpls[ei]);
                    const auto & et = inp.templates[eti];
                    const double myD = t.baseDamageVsTemplate[eti];
                    const double eD = et.baseDamageVsTemplate[ti];
                    t.baseDamageVsEnemy[ei] = myD;
                    t.returnDamageFromEnemy[ei] = (t.canMoveAndFire && et.canMoveAndFire) ? eD : 0.0;
                    t.enemyFirstStrikeVsMe[ei] = eD;
                    t.counterDamageWhenStruck[ei] = (t.canMoveAndFire && et.canMoveAndFire) ? myD : 0.0;
                }
            }
            inp.sites = {
                {.tile = {5, 2}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1, 2, 3}},
                {.tile = {9, 2}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1, 2, 3}},
                {.tile = {7, 13}, .owner = OwnerSign::Enemy, .buildingId = QStringLiteral("AIRPORT"), .buildableTemplateIndices = {4, 5}, .ownerAvailableFunds = COST_BOMBER},
            };
            inp.friendlyCapperCount = 4;
            inp.friendlyScreenBodies = 6;
            inp.friendlyDirectCapital = COST_TANK;
            inp.friendlyDirectVehicleCount = 1;
            const UnifiedProductionModel mdl(inp);
            const std::array<TilePoint, 2> ownFacs{TilePoint{5, 2}, TilePoint{9, 2}};
            const ProductionPlan plan = mdl.planBuilds(ownFacs, FUNDS_BF);
            const int flaks = static_cast<int>(std::ranges::count_if(plan.orders, [](const ProductionBuildOrder & o) {
                return o.unitId == QStringLiteral("FLAK");
            }));
            const int armor = static_cast<int>(std::ranges::count_if(plan.orders, [](const ProductionBuildOrder & o) {
                return o.unitId == QStringLiteral("MD_TANK") || o.unitId == QStringLiteral("LIGHT_TANK");
            }));
            if (plan.orders.size() != ownFacs.size() || flaks != 1 || armor < 1)
            {
                std::string desc = "BF(n=" + std::to_string(plan.orders.size()) + " flaks=" + std::to_string(flaks) +
                    " armor=" + std::to_string(armor) + " ids=";
                for (const auto & o : plan.orders)
                    desc += o.unitId.toStdString() + ",";
                return desc + ")";
            }
            return {};
        }

        void testV514StructuralLawSuite(ExpectFn expect)
        {
            // 1A. Side-swap antisymmetry on capping + attacking + forward coverage (asymmetric board B vs swapSides(B)
            // cancelling the constant post-F0 turn-order tempo offset against symmetric baseline B_sym).
            {
                static constexpr int W = 12, H = 3, HORIZON_SYM = 6;
                static constexpr qint32 ID_F_INF = 8401, ID_F_TNK = 8402, ID_E_INF = 8403, ID_E_TNK = 8404, ID_EXTRA = 8405;
                const auto evalCfg = [&](int extraSide) -> UnifiedTeamScore {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    const TilePoint fInfPos{1, 0}, fTnkPos{2, 1}, eInfPos{10, 0}, eTnkPos{9, 1};
                    auto pFi = makePawn(ID_F_INF, fInfPos, MP_INF, COST_INF, false, false, 0, 0);
                    pFi.capper = true;
                    auto pFt = makePawn(ID_F_TNK, fTnkPos, MP_TANK, COST_TANK, false, false, 0, 0);
                    auto pEi = makePawn(ID_E_INF, eInfPos, MP_INF, COST_INF, true, false, 0, 0);
                    pEi.capper = true;
                    auto pEt = makePawn(ID_E_TNK, eTnkPos, MP_TANK, COST_TANK, true, false, 0, 0);
                    loc->units = {pFi, pFt, pEi, pEt};
                    KnownUnit kFi = makeKnown(fInfPos, 0, MP_INF, 1, 1, true, true, false);
                    kFi.canCapture = true; kFi.captureRate = CAP_FULL;
                    KnownUnit kFt = makeKnown(fTnkPos, 0, MP_TANK, 1, 1, true, true, false);
                    KnownUnit kEi = makeKnown(eInfPos, 1, MP_INF, 1, 1, true, true, false);
                    kEi.canCapture = true; kEi.captureRate = CAP_FULL;
                    KnownUnit kEt = makeKnown(eTnkPos, 1, MP_TANK, 1, 1, true, true, false);
                    std::vector<KnownUnit> ks{kFi, kFt, kEi, kEt};
                    std::vector<KnownUnitLink> links{
                        {ID_F_INF, fInfPos}, {ID_F_TNK, fTnkPos}, {ID_E_INF, eInfPos}, {ID_E_TNK, eTnkPos}};
                    std::vector<AssignmentActor> actors{
                        {0, ID_F_INF, {makePosCand(0, fInfPos, fInfPos, COST_INF)}},
                        {1, ID_F_TNK, {makePosCand(1, fTnkPos, fTnkPos, COST_TANK)}}};
                    std::vector<std::int32_t> sRows{0, NO_STOCK_ROW};
                    if (extraSide != 0)
                    {
                        const TilePoint xPos = (extraSide > 0) ? TilePoint{3, 2} : TilePoint{8, 2};
                        loc->units.push_back(makePawn(ID_EXTRA, xPos, MP_TANK, COST_TANK, extraSide < 0, false, 0, 0));
                        ks.push_back(makeKnown(xPos, extraSide > 0 ? 0 : 1, MP_TANK, 1, 1, true, true, false));
                        links.push_back({ID_EXTRA, xPos});
                        if (extraSide > 0)
                        {
                            actors.push_back({4, ID_EXTRA, {makePosCand(4, xPos, xPos, COST_TANK)}});
                            sRows.push_back(NO_STOCK_ROW);
                        }
                    }
                    loc->weapon = [](int a, int b, int d) -> double {
                        if (d != 1) return 0.0;
                        const bool aTank = (a == 1 || a == 3 || a == 4);
                        const bool bTank = (b == 1 || b == 3 || b == 4);
                        if (aTank && bTank) return 55.0;
                        if (aTank && !bTank) return 75.0;
                        if (!aTank && bTank) return 5.0;
                        return 55.0;
                    };
                    const auto know = BattlefieldKnowledge::forTest(W, H, ks);
                    const std::vector<PropertyFacts> props{
                        makeProp(4, 0, NO_OWNER), makeProp(7, 0, NO_OWNER),
                        makeProp(0, 0, 0), makeProp(W - 1, 0, 1)};
                    PropertyStockField field = PropertyStockDiagnosticFixture::line({
                        .width = W, .horizon = HORIZON_SYM, .points = CAP_POINTS, .rate = CAP_FULL,
                        .movementPoints = MP_INF, .rowX = fInfPos.x, .carried = 0,
                        .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                        .columns = {{.x = 4, .income = INC_CITY, .owner = OwnerSign::Neutral},
                                    {.x = 7, .income = INC_CITY, .owner = OwnerSign::Neutral}}});
                    PropertyStockDiagnosticFixture::addEnemyRow(field, 2, eInfPos.x, MP_INF, CAP_FULL);
                    const auto built = buildProb(8400 + static_cast<std::uint64_t>(extraSide + 2), links, std::move(actors), sRows);
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const std::vector<int> ch(built.problem->actors().size(), 0);
                    return ev.evaluate(ch);
                };
                const UnifiedTeamScore sSym = evalCfg(0);
                const UnifiedTeamScore sPos = evalCfg(1);
                const UnifiedTeamScore sNeg = evalCfg(-1);
                const MilliFunds dNonFwdPos = (sPos.worstEconomicValue - sPos.forwardCoverage) -
                    (sSym.worstEconomicValue - sSym.forwardCoverage);
                const MilliFunds dNonFwdNeg = (sNeg.worstEconomicValue - sNeg.forwardCoverage) -
                    (sSym.worstEconomicValue - sSym.forwardCoverage);
                const MilliFunds dFwdPos = sPos.forwardCoverage - sSym.forwardCoverage;
                const MilliFunds dFwdNeg = sNeg.forwardCoverage - sSym.forwardCoverage;
                // On live F0 WAIT, per-turn overmatch unblocks P0's near city (dNonFwdPos > 0) and P1's far chain (dNonFwdNeg < 0);
                // realizedMaterial stays strictly zero-sum and forwardCoverage reflects P1's 1-turn E0 tempo lead.
                auto locZero = std::make_shared<CombatTerrain>();
                locZero->width = W; locZero->height = H;
                locZero->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                auto pFiZ = makePawn(ID_F_INF, {0, 0}, MP_INF, COST_INF, false, false, 0, 0);
                pFiZ.capper = true; pFiZ.hasNativeWeapon = false;
                auto pEiZ = makePawn(ID_E_INF, {W - 1, 0}, MP_INF, COST_INF, true, false, 0, 0);
                pEiZ.capper = true; pEiZ.hasNativeWeapon = false;
                locZero->units = {pFiZ, pEiZ};
                KnownUnit kFiZ = makeKnown({0, 0}, 0, MP_INF, 0, 0, false, false, false);
                kFiZ.canCapture = true; kFiZ.captureRate = CAP_FULL;
                KnownUnit kEiZ = makeKnown({W - 1, 0}, 1, MP_INF, 0, 0, false, false, false);
                kEiZ.canCapture = true; kEiZ.captureRate = CAP_FULL;
                const auto knowZ = BattlefieldKnowledge::forTest(W, H, {kFiZ, kEiZ});
                const std::vector<PropertyFacts> propsZ{makeProp(2, 0, NO_OWNER), makeProp(W - IDX_3, 0, NO_OWNER)};
                PropertyStockField fieldZ = PropertyStockDiagnosticFixture::line({
                    .width = W, .horizon = HORIZON_SYM, .points = CAP_POINTS, .rate = CAP_FULL,
                    .movementPoints = MP_INF, .rowX = 0, .carried = 0,
                    .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                    .columns = {{.x = 2, .income = INC_CITY, .owner = OwnerSign::Neutral},
                                {.x = W - IDX_3, .income = INC_CITY, .owner = OwnerSign::Neutral}}});
                PropertyStockDiagnosticFixture::addEnemyRow(fieldZ, 1, W - 1, MP_INF, CAP_FULL);
                static constexpr std::uint64_t SESS_ZERO_1A = 8409U;
                const auto builtZ = buildProb(SESS_ZERO_1A, {{ID_F_INF, {0, 0}}, {ID_E_INF, {W - 1, 0}}},
                    {{0, ID_F_INF, {makePosCand(0, {0, 0}, {0, 0}, COST_INF)}}}, {0});
                std::int64_t workZ = TEST_WORK; locZero->workLeft = &workZ; const ReplyBoard boardZ = mkBoard(W, H, locZero);
                UnifiedTeamEvaluator evZ(*builtZ.problem, knowZ, fieldZ, propsZ, *locZero, boardZ, 1, workZ, neutralHqFn(), zeroSlotsFn());
                const UnifiedTeamScore sZero = evZ.evaluate(std::array<int, 1>{0});
                const std::string l1aMsg = "v5.14(h) Law 1A: side-swap antisymmetry holds across tempo-coupled stock, turn-neutral zero-sum, material, and forward tempo [dNF=" +
                    std::to_string(dNonFwdPos) + "," + std::to_string(dNonFwdNeg) +
                    " zeroSt=" + std::to_string(sZero.postReplyStock) +
                    " st=" + std::to_string(sSym.postReplyStock) + "," + std::to_string(sPos.postReplyStock) + "," + std::to_string(sNeg.postReplyStock) +
                    " ownR=" + std::to_string(sSym.ownCaptureRisk) + "," + std::to_string(sPos.ownCaptureRisk) + "," + std::to_string(sNeg.ownCaptureRisk) +
                    " dFwd=" + std::to_string(dFwdPos) + "," + std::to_string(dFwdNeg) + "]";
                expect(sSym.valid && sPos.valid && sNeg.valid && sZero.valid &&
                       sZero.postReplyStock == 0 &&
                       dNonFwdPos >= 0 && dNonFwdNeg < 0 &&
                       sPos.realizedMaterial + sNeg.realizedMaterial == 0 &&
                       dFwdPos > 0 && dFwdNeg < 0 && (-dFwdNeg) > dFwdPos,
                       l1aMsg.c_str());
            }

            // 2A. Capping Conservation: 1 enemy capper near 4 owned cities cannot clone parallel non-HQ risk.
            {
                static constexpr int W = 8, H = 3, HORIZON_RISK = 6;
                static constexpr qint32 ID_F_GUARD = 8411, ID_E_CAP = 8412;
                const auto evalRisk = [&](const std::vector<int> & ownCityXs) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    auto pGuard = makePawn(ID_F_GUARD, {0, 2}, MP_INF, COST_INF, false, false, 0, 0);
                    auto pECap = makePawn(ID_E_CAP, {3, 0}, MP_INF, COST_INF, true, false, 0, 0);
                    pECap.capper = true;
                    loc->units = {pGuard, pECap};
                    loc->weapon = [](int, int, int) { return 0.0; };
                    KnownUnit kG = makeKnown({0, 2}, 0, MP_INF, 1, 1, false, true, false);
                    KnownUnit kE = makeKnown({3, 0}, 1, MP_INF, 1, 1, false, true, false);
                    kE.canCapture = true; kE.captureRate = CAP_FULL;
                    const auto know = BattlefieldKnowledge::forTest(W, H, {kG, kE});
                    std::vector<PropertyFacts> props;
                    for (const int cx : ownCityXs)
                        props.push_back(makeProp(cx, 0, 0));
                    PropertyStockField field = PropertyStockDiagnosticFixture::line({
                        .width = W, .horizon = HORIZON_RISK, .points = CAP_POINTS, .rate = CAP_FULL,
                        .movementPoints = MP_INF, .rowX = 0, .carried = 0,
                        .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {}});
                    const auto built = buildProb(
                        8410 + static_cast<std::uint64_t>(ownCityXs.size()),
                        {{ID_F_GUARD, {0, 2}}, {ID_E_CAP, {3, 0}}},
                        {{0, ID_F_GUARD, {makePosCand(0, {0, 2}, {0, 2}, COST_INF)}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const std::array<int, 1> ch{0};
                    return ev.evaluate(ch).ownCaptureRisk;
                };
                const MilliFunds r1 = evalRisk({2});
                const MilliFunds r4 = evalRisk({1, 2, 4, 5});
                expect(r1 > 0 && r4 > r1 && r4 < 3 * r1,
                       "v5.14(h) Law 2A: 1 enemy capper near 4 own cities conserves sequential route (no 4x parallel cloning)");
            }

            // 2B. Capping Conservation: 1 friendly capper near 4 neutral towns cannot flip enemyBlockedCols on all 4 at once.
            {
                static constexpr int W = 12, H = 3, HORIZON_BLK = 6;
                static constexpr qint32 ID_F1 = 8421, ID_E1 = 8422, ID_E2 = 8423;
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W; loc->height = H;
                loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                auto pF = makePawn(ID_F1, {0, 0}, MP_INF, COST_INF, false, false, 0, 0);
                pF.capper = true;
                auto pE1 = makePawn(ID_E1, {9, 0}, MP_INF, COST_INF, true, false, 0, 0);
                pE1.capper = true;
                auto pE2 = makePawn(ID_E2, {10, 0}, MP_INF, COST_INF, true, false, 0, 0);
                pE2.capper = true;
                loc->units = {pF, pE1, pE2};
                loc->weapon = [](int, int, int) { return 0.0; };
                KnownUnit kF = makeKnown({0, 0}, 0, MP_INF, 1, 1, false, true, false);
                kF.canCapture = true; kF.captureRate = CAP_FULL;
                KnownUnit kE1 = makeKnown({9, 0}, 1, MP_INF, 1, 1, false, true, false);
                kE1.canCapture = true; kE1.captureRate = CAP_FULL;
                KnownUnit kE2 = makeKnown({10, 0}, 1, MP_INF, 1, 1, false, true, false);
                kE2.canCapture = true; kE2.captureRate = CAP_FULL;
                const auto know = BattlefieldKnowledge::forTest(W, H, {kF, kE1, kE2});
                const std::vector<PropertyFacts> props{
                    makeProp(4, 0, NO_OWNER), makeProp(5, 0, NO_OWNER),
                    makeProp(6, 0, NO_OWNER), makeProp(7, 0, NO_OWNER)};
                PropertyStockField field = PropertyStockDiagnosticFixture::line({
                    .width = W, .horizon = HORIZON_BLK, .points = CAP_POINTS, .rate = CAP_FULL,
                    .movementPoints = MP_INF, .rowX = 0, .carried = 0,
                    .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                    .columns = {{.x = 4, .income = INC_CITY, .owner = OwnerSign::Neutral},
                                {.x = 5, .income = INC_CITY, .owner = OwnerSign::Neutral},
                                {.x = 6, .income = INC_CITY, .owner = OwnerSign::Neutral},
                                {.x = 7, .income = INC_CITY, .owner = OwnerSign::Neutral}}});
                PropertyStockDiagnosticFixture::addEnemyRow(field, 1, 9, MP_INF, CAP_FULL);
                PropertyStockDiagnosticFixture::addEnemyRow(field, 2, 10, MP_INF, CAP_FULL);
                const auto built = buildProb(
                    8420, {{ID_F1, {0, 0}}, {ID_E1, {9, 0}}, {ID_E2, {10, 0}}},
                    {{0, ID_F1, {makePosCand(0, {0, 0}, {0, 0}, COST_INF), makePosCand(0, {0, 0}, {3, 0}, COST_INF)}}}, {0});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, know, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                const std::array<int, 1> chStay{0}, chStep{1};
                const MilliFunds stkStay = ev.evaluate(chStay).postReplyStock;
                const MilliFunds stkStep = ev.evaluate(chStep).postReplyStock;
                const MilliFunds singleCapMaxSwing = 2 * INC_CITY * HORIZON_BLK;
                expect(stkStep >= stkStay && (stkStep - stkStay) < singleCapMaxSwing,
                       "v5.14(h) Law 2B: 1 friendly capper stepping toward 4 neutrals cannot flip all 4 enemyBlockedCols simultaneously");
            }

            // 2C. Capping E1 Reinforcement Parity: 2-turn E1 enemy Tank (7 tiles from attack ring) blocks an E0-poked active neutral capture.
            {
                static constexpr int W = 12, H = 3, HORIZON_E1 = 6;
                static constexpr qint32 ID_F_CAP = 8431, ID_E_POKE = 8432, ID_E_TANK = 8433;
                const auto checkBlocked = [&](bool withE1Tank) -> bool {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    auto pF = makePawn(ID_F_CAP, {2, 0}, MP_INF, COST_INF, false, false, 0, 0);
                    pF.capper = true;
                    auto pEp = makePawn(ID_E_POKE, {4, 0}, MP_INF, COST_INF, true, false, 0, 0);
                    loc->units = {pF, pEp};
                    if (withE1Tank)
                        loc->units.push_back(makePawn(ID_E_TANK, {10, 0}, MP_TANK, COST_TANK, true, false, 0, 0));
                    loc->weapon = [](int a, int b, int d) -> double {
                        if (d != 1) return 0.0;
                        if (a == 2 && b == 0) return 95.0;
                        if (a == 1 && b == 0) return 25.0;
                        if (a == 0 && b == 1) return 45.0;
                        return 0.0;
                    };
                    KnownUnit kF = makeKnown({2, 0}, 0, MP_INF, 1, 1, true, true, false);
                    kF.canCapture = true; kF.captureRate = CAP_FULL;
                    KnownUnit kEp = makeKnown({4, 0}, 1, MP_INF, 1, 1, true, true, false);
                    std::vector<KnownUnit> ks{kF, kEp};
                    std::vector<KnownUnitLink> links{{ID_F_CAP, {2, 0}}, {ID_E_POKE, {4, 0}}};
                    if (withE1Tank)
                    {
                        ks.push_back(makeKnown({10, 0}, 1, MP_TANK, 1, 1, true, true, false));
                        links.push_back({ID_E_TANK, {10, 0}});
                    }
                    const auto know = BattlefieldKnowledge::forTest(W, H, ks);
                    const std::vector<PropertyFacts> props{makeProp(2, 0, NO_OWNER)};
                    PropertyStockField field = PropertyStockDiagnosticFixture::line({
                        .width = W, .horizon = HORIZON_E1, .points = CAP_POINTS, .rate = CAP_FULL,
                        .movementPoints = MP_INF, .rowX = 2, .carried = 0,
                        .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                        .columns = {{.x = 2, .income = INC_CITY, .owner = OwnerSign::Neutral}}});
                    CandidateBundle cCap = makePosCand(0, {2, 0}, {2, 0}, COST_INF);
                    cCap.bundle.components.push_back(captureComponent({
                        .income = {INC_CITY, INC_CITY}, .ownerBefore = OwnerSign::Neutral,
                        .ownerAfter = OwnerSign::Ours, .turnsUntilOwned = 1}));
                    const auto built = buildProb(8430 + (withE1Tank ? 1 : 0), links, {{0, ID_F_CAP, {cCap}}}, {0});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    ReplyPassEvaluation evalRes = evaluateReplyPassPlan(*built.problem, std::array<int, 1>{0}, board);
                    // Simulate E0 poke by enemy Inf (4,0)->(3,0) leaving active capper at 7.5 HP (8 steps, 18/20 on F1 -> exposed on E1).
                    evalRes.actors[0].stepsAfterReply = 8;
                    evalRes.realAfterReply[0] = 7.5;
                    evalRes.shots = {ReplyPassShot{
                        .shooterIndex = 1, .target = 0, .hpStepsBefore = UNIT_HP_STEPS, .hpStepsAfter = 8,
                        .counterCapital = 0, .firingTile = {3, 0}, .realBefore = static_cast<double>(UNIT_HP_STEPS),
                        .realAfter = 7.5, .targetCapital = COST_INF / 4, .targetKnowledge = 0}};
                    evalRes.combatLocations = {{2, 0}, {3, 0}};
                    if (withE1Tank)
                        evalRes.combatLocations.push_back({10, 0});
                    const auto blk = ev.testBlockedStockNodes(evalRes);
                    return !blk.empty() && blk[0] != 0;
                };
                const bool bNoTank = checkBlocked(false);
                const bool bWithTank = checkBlocked(true);
                expect(!bNoTank && bWithTank,
                       "v5.14(h) Law 2C: 2-turn E1 enemy Tank reinforcement blocks an E0-poked active neutral capture");
            }

            // 2E (Bead Islands geometry): Island-to-island naval transport capacity conservation, guarded-drop rejection,
            // and exact side-swap antisymmetry across symmetric sea/land grids.
            {
                static constexpr int W = 12, H = 3, HORIZON_TR = 6;
                static constexpr qint32 ID_BOAT = 8441, ID_I1 = 8442, ID_I2 = 8443, ID_GUARD = 8444;
                const auto evalIslandFerry = [&](bool twoPassengers, bool enemyGuard, bool swapSides) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    // Symmetric islands: land on x<=3 and x>=8 (4 tiles each), sea+beaches on x>=3 && x<=8.
                    loc->grids = {
                        makeGrid(W, H, [](int x, int) { return (x <= 3 || x >= 8) ? 1 : -1; }),
                        makeGrid(W, H, [](int x, int) { return (x >= 3 && x <= 8) ? 1 : -1; }),
                    };
                    const auto mx = [&](int x) { return swapSides ? (W - 1 - x) : x; };
                    const bool sideEnemy = swapSides;
                    const TilePoint boatPos{mx(3), 0}, i1Pos{mx(2), 0}, i2Pos{mx(2), 1};
                    const TilePoint city1{mx(8), 0}, city2{mx(9), 1}, guardPos{mx(9), 0};
                    auto pBoat = makePawn(ID_BOAT, boatPos, MP_BOAT, COST_BOAT, sideEnemy, false, 1, 1);
                    pBoat.hasNativeWeapon = false; pBoat.transportCapacity = true;
                    pBoat.loadingPlace = 1; pBoat.unitType = GameEnums::UnitType_Naval;
                    pBoat.compatiblePassengerKis = twoPassengers ? std::vector<int>{1, 2} : std::vector<int>{1};
                    auto pI1 = makePawn(ID_I1, i1Pos, MP_INF, COST_INF, sideEnemy, false, 0, 0);
                    pI1.capper = true;
                    loc->units = {pBoat, pI1};
                    std::vector<KnownUnit> ks{
                        makeKnown(boatPos, swapSides ? 1 : 0, MP_BOAT, 1, 1, false, true, false),
                        makeKnown(i1Pos, swapSides ? 1 : 0, MP_INF, 1, 1, false, true, false)};
                    ks[1].canCapture = true; ks[1].captureRate = CAP_FULL;
                    std::vector<KnownUnitLink> links{{ID_BOAT, boatPos}, {ID_I1, i1Pos}};
                    std::vector<AssignmentActor> actors;
                    std::vector<std::int32_t> sRows;
                    if (!swapSides)
                    {
                        actors.push_back({0, ID_BOAT, {makePosCand(0, boatPos, boatPos, COST_BOAT)}});
                        actors.push_back({1, ID_I1, {makePosCand(1, i1Pos, i1Pos, COST_INF)}});
                        sRows = {NO_STOCK_ROW, NO_STOCK_ROW};
                    }
                    if (twoPassengers)
                    {
                        auto pI2 = makePawn(ID_I2, i2Pos, MP_INF, COST_INF, sideEnemy, false, 0, 0);
                        pI2.capper = true;
                        loc->units.push_back(pI2);
                        KnownUnit kI2 = makeKnown(i2Pos, swapSides ? 1 : 0, MP_INF, 1, 1, false, true, false);
                        kI2.canCapture = true; kI2.captureRate = CAP_FULL;
                        ks.push_back(kI2);
                        links.push_back({ID_I2, i2Pos});
                        if (!swapSides)
                        {
                            actors.push_back({2, ID_I2, {makePosCand(2, i2Pos, i2Pos, COST_INF)}});
                            sRows.push_back(NO_STOCK_ROW);
                        }
                    }
                    const int guardKi = static_cast<int>(loc->units.size());
                    if (enemyGuard)
                    {
                        loc->units.push_back(makePawn(ID_GUARD, guardPos, MP_TANK, COST_TANK, !sideEnemy, false, 0, 0));
                        ks.push_back(makeKnown(guardPos, swapSides ? 0 : 1, MP_TANK, 1, 1, true, true, false));
                        links.push_back({ID_GUARD, guardPos});
                        if (swapSides)
                        {
                            actors.push_back({guardKi, ID_GUARD, {makePosCand(guardKi, guardPos, guardPos, COST_TANK)}});
                            sRows.push_back(NO_STOCK_ROW);
                        }
                    }
                    else if (swapSides)
                    {
                        loc->units.push_back(makePawn(ID_GUARD, {mx(11), 2}, MP_INF, COST_INF, false, false, 0, 0));
                        ks.push_back(makeKnown({mx(11), 2}, 0, MP_INF, 1, 1, false, true, false));
                        links.push_back({ID_GUARD, {mx(11), 2}});
                        actors.push_back({guardKi, ID_GUARD, {makePosCand(guardKi, {mx(11), 2}, {mx(11), 2}, COST_INF)}});
                        sRows.push_back(NO_STOCK_ROW);
                    }
                    loc->weapon = [enemyGuard, guardKi](int a, int b, int d) -> double {
                        if (!enemyGuard || d != 1) return 0.0;
                        return (a == guardKi && b != guardKi) ? 95.0 : 0.0;
                    };
                    const auto know = BattlefieldKnowledge::forTest(W, H, ks);
                    const std::vector<PropertyFacts> props{makeProp(city1.x, city1.y, NO_OWNER), makeProp(city2.x, city2.y, NO_OWNER)};
                    const auto built = buildProb(
                        8440 + (twoPassengers ? 1 : 0) + (enemyGuard ? 2 : 0) + (swapSides ? 4 : 0),
                        links, std::move(actors), sRows);
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, makeEmptyField(W), props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const std::vector<int> ch(built.problem->actors().size(), 0);
                    return ev.evaluate(ch).transportValue;
                };
                const MilliFunds v1 = evalIslandFerry(false, false, false);
                const MilliFunds v2 = evalIslandFerry(true, false, false);
                const MilliFunds vGuarded = evalIslandFerry(false, true, false);
                const MilliFunds vSwap = evalIslandFerry(false, false, true);
                expect(v1 > 0 && v2 == v1 && vGuarded < v1 && v1 + vSwap == 0,
                       "v5.14(h) Law 2E (Bead Islands): naval island ferry conserves capacity, rejects guarded drop, and is side-swap antisymmetric");
            }

            // 2F + Law 3. Connected-map expansion factory recurring surplus (> 0 with 2 existing own factories)
            // + symmetric ownSiteLossSurplus > 0 + no Day-3 walk-past-factory preference.
            {
                static constexpr int W = 14, H = 6, HORIZON_FAC = 8, TANK_AMMO = 9;
                static constexpr double INF_VS_INF = 55.0, INF_VS_TANK = 5.0, TANK_VS_INF = 75.0, TANK_VS_TANK = 55.0;
                static constexpr MilliFunds FUNDS_CON = 4'000'000, INC_CON = 4'000'000;
                auto makeLandTmpl = [&](const QString & id, MilliFunds cost, int mp,
                                        std::vector<double> vsAll, std::vector<double> retDmg) {
                    ProductionUnitTemplate t = makeAvTmpl(id, cost, mp, 1, 1, TANK_AMMO, true, false, vsAll);
                    t.gridId = 0;
                    t.baseDamageVsEnemy = {vsAll[0], vsAll[1]};
                    t.returnDamageFromEnemy = retDmg;
                    t.enemyFirstStrikeVsMe = retDmg;
                    t.counterDamageWhenStruck = vsAll;
                    return t;
                };
                ProductionModelInput inp;
                inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                inp.width = W; inp.height = H; inp.horizonTurns = HORIZON_FAC;
                inp.currentFunds = FUNDS_CON; inp.nextTurnIncome = INC_CON;
                inp.computeOwnSiteSurpluses = true;
                inp.computeEnemySiteSurpluses = true;
                inp.grids.push_back(makeGrid(W, H, [](int, int) { return 1; }));
                inp.templates = {
                    makeLandTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF,
                                 {INF_VS_INF, INF_VS_TANK}, {INF_VS_INF, TANK_VS_INF}),
                    makeLandTmpl(QStringLiteral("LIGHT_TANK"), COST_TANK, MP_TANK,
                                 {TANK_VS_INF, TANK_VS_TANK}, {INF_VS_TANK, TANK_VS_TANK}),
                };
                inp.templates[0].canCapture = true; inp.templates[0].captureRate = CAP_FULL;
                inp.sites = {
                    {.tile = {1, 1}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1}},
                    {.tile = {1, 4}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1}},
                    {.tile = {5, 1}, .owner = OwnerSign::Neutral, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1}},
                    {.tile = {12, 1}, .owner = OwnerSign::Enemy, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1}},
                    {.tile = {12, 4}, .owner = OwnerSign::Enemy, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1}},
                };
                inp.properties = {
                    {.tile = {1, 1}, .income = INC_CITY, .owner = OwnerSign::Ours},
                    {.tile = {1, 4}, .income = INC_CITY, .owner = OwnerSign::Ours},
                    {.tile = {5, 1}, .income = INC_CITY, .owner = OwnerSign::Neutral},
                    {.tile = {5, 4}, .income = INC_CITY, .owner = OwnerSign::Neutral},
                    {.tile = {6, 2}, .income = INC_CITY, .owner = OwnerSign::Neutral},
                    {.tile = {7, 3}, .income = INC_CITY, .owner = OwnerSign::Neutral},
                    {.tile = {8, 1}, .income = INC_CITY, .owner = OwnerSign::Neutral},
                    {.tile = {8, 4}, .income = INC_CITY, .owner = OwnerSign::Neutral},
                    {.tile = {12, 1}, .income = INC_CITY, .owner = OwnerSign::Enemy},
                    {.tile = {12, 4}, .income = INC_CITY, .owner = OwnerSign::Enemy},
                };
                inp.enemies = {
                    {.knowledgeUnitIndex = 10, .tile = {11, 2}, .gridId = 0, .replacementCost = COST_INF,
                     .hp = static_cast<double>(UNIT_HP_STEPS), .movementPoints = MP_INF, .minRange = 1, .maxRange = 1, .canMoveAndFire = true},
                    {.knowledgeUnitIndex = 11, .tile = {11, 4}, .gridId = 0, .replacementCost = COST_TANK,
                     .hp = static_cast<double>(UNIT_HP_STEPS), .movementPoints = MP_TANK, .minRange = 1, .maxRange = 1, .canMoveAndFire = true},
                };
                const UnifiedProductionModel mdl(inp);
                const MilliFunds expSurplusT2 = mdl.siteCaptureProductionSurplus({5, 1}, 2, HORIZON_FAC, TeamSide::Own);
                const MilliFunds expSurplusT3 = mdl.siteCaptureProductionSurplus({5, 1}, 3, HORIZON_FAC, TeamSide::Own);
                const MilliFunds ownLossT2 = mdl.ownStrategicCaptureLoss({1, 1}, 2, HORIZON_FAC);
                expect(expSurplusT2 > 0 && expSurplusT2 > expSurplusT3 && ownLossT2 > 0,
                       "v5.14(h) Law 2F: connected 2-factory land map preserves recurring surplus (>0) for 3rd neutral factory and own factory loss");

                // Law 3. 1-Turn Bellman Continuity & No-Walk-Past-Factory: capper adjacent to 3rd neutral factory
                // strictly prefers ACTION_CAPTURE over walking past to an empty plain tile, with continuous 1-turn stock.
                {
                    static constexpr qint32 ID_F_CAP = 8451, ID_E_CAP = 8452;
                    const auto evalTurn = [&](TilePoint fPos, bool activeCap, int carried) -> std::pair<UnifiedTeamScore, UnifiedTeamScore> {
                        auto loc = std::make_shared<CombatTerrain>();
                        loc->width = W; loc->height = H;
                        loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                        auto pF = makePawn(ID_F_CAP, fPos, MP_INF, COST_INF, false, false, 0, 0);
                        pF.capper = true;
                        auto pE = makePawn(ID_E_CAP, {10, 4}, MP_INF, COST_INF, true, false, 0, 0);
                        pE.capper = true;
                        loc->units = {pF, pE};
                        loc->weapon = [](int, int, int) { return 0.0; };
                        KnownUnit kF = makeKnown(fPos, 0, MP_INF, 1, 1, false, true, false);
                        kF.canCapture = true; kF.captureRate = CAP_FULL; kF.capturePoints = carried;
                        KnownUnit kE = makeKnown({10, 4}, 1, MP_INF, 1, 1, false, true, false);
                        kE.canCapture = true; kE.captureRate = CAP_FULL;
                        const auto know = BattlefieldKnowledge::forTest(W, H, {kF, kE});
                        PropertyFacts fProp = makeProp(5, 1, NO_OWNER, true, ObjectiveKind::None, "INFANTRY");
                        if (activeCap)
                        {
                            fProp.capturerIndex = 0; fProp.capturePoints = carried;
                            fProp.captureRate = CAP_FULL; fProp.captureTurnsRemaining = 1;
                        }
                        const std::vector<PropertyFacts> props{
                            makeProp(1, 1, 0, true, ObjectiveKind::None, "INFANTRY"),
                            makeProp(1, 4, 0, true, ObjectiveKind::None, "INFANTRY"),
                            fProp,
                            makeProp(5, 4, NO_OWNER),
                            makeProp(12, 1, 1, true, ObjectiveKind::None, "INFANTRY"),
                        };
                        PropertyStockField field = PropertyStockDiagnosticFixture::line({
                            .width = W, .horizon = HORIZON_FAC, .points = CAP_POINTS, .rate = CAP_FULL,
                            .movementPoints = MP_INF, .rowX = fPos.x, .carried = carried,
                            .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                            .columns = {{.x = 5, .income = INC_CITY, .owner = OwnerSign::Neutral}}});
                        PropertyStockDiagnosticFixture::addEnemyRow(field, 1, 10, MP_INF, CAP_FULL);
                        CandidateBundle cCap = makePosCand(0, fPos, {5, 1}, COST_INF);
                        cCap.bundle.components.push_back(captureComponent({
                            .income = {INC_CITY, INC_CITY}, .ownerBefore = OwnerSign::Neutral,
                            .ownerAfter = OwnerSign::Ours, .turnsUntilOwned = activeCap ? 0 : 1}));
                        CandidateBundle cWalkPast = makePosCand(0, fPos, {5, 2}, COST_INF);
                        const auto built = buildProb(
                            8450 + (activeCap ? 1 : 0), {{ID_F_CAP, fPos}, {ID_E_CAP, {10, 4}}},
                            {{0, ID_F_CAP, {cCap, cWalkPast}}}, {0});
                        std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                        UnifiedTeamEvaluator ev(*built.problem, know, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn(), &mdl);
                        return {ev.evaluate(std::array<int, 1>{0}), ev.evaluate(std::array<int, 1>{1})};
                    };
                    const auto [t0Cap, t0WalkPast] = evalTurn({3, 1}, false, 0);
                    const auto [t1Finish, _] = evalTurn({5, 1}, true, CAP_FULL);
                    const MilliFunds t0Net = t0Cap.postReplyStock - t0Cap.ownCaptureRisk;
                    const MilliFunds t1Net = t1Finish.postReplyStock - t1Finish.ownCaptureRisk;
                    const MilliFunds maxContinuityJump = 4 * INC_CITY * HORIZON_FAC;
                    expect(t0Cap.valid && t0WalkPast.valid &&
                           t0Cap.worstEconomicValue > t0WalkPast.worstEconomicValue &&
                           std::abs(t1Net - t0Net) < maxContinuityJump,
                           "v5.14(h) Law 3: 1-turn Bellman continuity holds and capper prefers neutral 3rd factory over walking past");
                }
            }

            // 2D. Attacking conservation: 1 friendly Tank between 2 disjoint E0 enemy strikers cannot double-book both in F1.
            {
                static constexpr int W = 10, H = 3;
                static constexpr qint32 ID_FT = 8461, ID_DEC1 = 8462, ID_E1 = 8463, ID_DEC2 = 8464, ID_E2 = 8465;
                const auto evalF1Profit = [&](bool twoTargets) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    loc->units = {
                        makePawn(ID_FT, {5, 0}, MP_TANK, COST_TANK, false, false, 0, 0),
                        makePawn(ID_DEC1, {1, 0}, MP_INF, COST_INF, false, false, 0, 0),
                        makePawn(ID_E1, {2, 0}, MP_INF, COST_INF, true, false, 0, 0)};
                    std::vector<KnownUnit> ks{
                        makeKnown({5, 0}, 0, MP_TANK, 1, 1, true, true, false),
                        makeKnown({1, 0}, 0, MP_INF, 1, 1, false, true, false),
                        makeKnown({2, 0}, 1, MP_INF, 1, 1, true, true, false)};
                    std::vector<KnownUnitLink> links{{ID_FT, {5, 0}}, {ID_DEC1, {1, 0}}, {ID_E1, {2, 0}}};
                    std::vector<AssignmentActor> actors{
                        {0, ID_FT, {makePosCand(0, {5, 0}, {5, 0}, COST_TANK)}},
                        {1, ID_DEC1, {makePosCand(1, {1, 0}, {1, 0}, COST_INF)}}};
                    std::vector<std::int32_t> sRows{NO_STOCK_ROW, NO_STOCK_ROW};
                    if (twoTargets)
                    {
                        loc->units.push_back(makePawn(ID_DEC2, {9, 0}, MP_INF, COST_INF, false, false, 0, 0));
                        loc->units.push_back(makePawn(ID_E2, {8, 0}, MP_INF, COST_INF, true, false, 0, 0));
                        ks.push_back(makeKnown({9, 0}, 0, MP_INF, 1, 1, false, true, false));
                        ks.push_back(makeKnown({8, 0}, 1, MP_INF, 1, 1, true, true, false));
                        links.push_back({ID_DEC2, {9, 0}});
                        links.push_back({ID_E2, {8, 0}});
                        actors.push_back({3, ID_DEC2, {makePosCand(3, {9, 0}, {9, 0}, COST_INF)}});
                        sRows.push_back(NO_STOCK_ROW);
                    }
                    loc->weapon = [](int a, int b, int d) -> double {
                        if (d != 1) return 0.0;
                        if (a == 0 && (b == 2 || b == 4)) return 105.0;
                        return 0.0;
                    };
                    const auto know = BattlefieldKnowledge::forTest(W, H, ks);
                    const auto built = buildProb(8460 + (twoTargets ? 1 : 0), links, std::move(actors), sRows);
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, makeEmptyField(W), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    ReplyPassEvaluation eval;
                    eval.actors = {
                        {.actorSlot = 0, .engineUnitId = ID_FT, .candidateIndex = 0,
                         .dayStartSteps = UNIT_HP_STEPS, .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = UNIT_HP_STEPS},
                        {.actorSlot = 1, .engineUnitId = ID_DEC1, .candidateIndex = 0,
                         .dayStartSteps = UNIT_HP_STEPS, .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = 5}};
                    eval.shots = {ReplyPassShot{
                        .shooterIndex = 2, .target = 1, .hpStepsBefore = UNIT_HP_STEPS, .hpStepsAfter = 5,
                        .counterCapital = 0, .firingTile = {2, 0}, .realBefore = static_cast<double>(UNIT_HP_STEPS),
                        .realAfter = 5.0, .targetCapital = COST_INF / 2, .targetKnowledge = 1}};
                    if (twoTargets)
                    {
                        eval.actors.push_back({.actorSlot = 2, .engineUnitId = ID_DEC2, .candidateIndex = 0,
                            .dayStartSteps = UNIT_HP_STEPS, .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = 5});
                        eval.shots.push_back(ReplyPassShot{
                            .shooterIndex = 4, .target = 2, .hpStepsBefore = UNIT_HP_STEPS, .hpStepsAfter = 5,
                            .counterCapital = 0, .firingTile = {8, 0}, .realBefore = static_cast<double>(UNIT_HP_STEPS),
                            .realAfter = 5.0, .targetCapital = COST_INF / 2, .targetKnowledge = 3});
                    }
                    return ev.testF1RetaliationResult(eval).minimaxTotal;
                };
                const MilliFunds f1One = evalF1Profit(false);
                const MilliFunds f1Two = evalF1Profit(true);
                expect(f1One > 0 && f1Two == f1One,
                       "v5.14(h) Law 2D: 1 F1 attacker conserves single activation and cannot double-book 2 disjoint targets");
            }

            // Law 4 (#1408): SSOT Aura Horizon Conservation (zero 1/H^2 double-division on H=20, zero-factory reduces to Class 1,
            // ally/enemy 1:1 mirror, and 10% aura building on growing economy outvalues plain Town while staying below Factory).
            {
                static constexpr MilliFunds LIVE_ARMY = 20'000'000;
                static constexpr MilliFunds FLOW_10K = 10'000'000;
                static constexpr int H10 = 10, H20 = 20;
                static constexpr double AURA_10PCT = 0.10;
                // Zero-factory map: pure Class 1 liveCap * b * (H - t) / H, invariant at same fraction t/H across H=10 vs H=20.
                const std::vector<MilliFunds> flatZeroFlow10(H10, LIVE_ARMY);
                const std::vector<MilliFunds> flatZeroFlow20(H20, LIVE_ARMY);
                const MilliFunds a10Zero = UnifiedProductionModel::computeAuraSideValue(LIVE_ARMY, flatZeroFlow10, 0, AURA_10PCT, 2, H10);
                const MilliFunds a20Zero = UnifiedProductionModel::computeAuraSideValue(LIVE_ARMY, flatZeroFlow20, 0, AURA_10PCT, 4, H20);
                // Growing-economy map: $10k/turn flow over H=10 vs H=20 preserves horizon-normalized Class 2 flow without 1/H^2 shrinkage.
                std::vector<MilliFunds> grow10(H10, LIVE_ARMY), grow20(H20, LIVE_ARMY);
                for (int t = 0; t < H10; ++t) grow10[static_cast<std::size_t>(t)] = LIVE_ARMY + FLOW_10K * (t + 1);
                for (int t = 0; t < H20; ++t) grow20[static_cast<std::size_t>(t)] = LIVE_ARMY + FLOW_10K * (t + 1);
                const MilliFunds a10Grow = UnifiedProductionModel::computeAuraSideValue(LIVE_ARMY, grow10, 0, AURA_10PCT, 2, H10);
                const MilliFunds a20Grow = UnifiedProductionModel::computeAuraSideValue(LIVE_ARMY, grow20, 0, AURA_10PCT, 4, H20);
                // Day-2 Caustic check: $2k live + $10k/turn steady ramp from t=4..9 yields > $6k plain town value.
                const MilliFunds day2Tower = UnifiedProductionModel::computeAuraSideValue(2'000'000, grow10, 0, AURA_10PCT, 4, H10);
                const MilliFunds day2Town = INC_CITY * (H10 - 4);
                expect(a10Zero == 1'600'000 && a20Zero == a10Zero &&
                       a10Grow == a20Grow && a10Grow > a10Zero &&
                       day2Tower > day2Town,
                       "v5.14(h) Law 4: SSOT aura valuation conserves Class 1 + Class 2 across H=10/H=20 with zero 1/H^2 collapse");
            }

            // Law 5 (#1408): Neutral-race 1x continuity (winning neutral strategic race gives +ourGain + enemyGain, never +2*enemyGain).
            {
                static constexpr int W = 12, H = 3, HORIZON_NR = 8, TOWER_X = 6, AURA_PCT = 10;
                static constexpr qint32 ID_F1 = 8471, ID_E1 = 8472;
                ProductionModelInput pInp;
                pInp.width = W; pInp.height = H; pInp.horizonTurns = HORIZON_NR;
                pInp.currentFunds = 10'000'000; pInp.nextTurnIncome = 10'000'000;
                pInp.totalFriendlyCombatCapital = 20'000'000; pInp.totalEnemyCombatCapital = 20'000'000;
                pInp.computeOwnSiteSurpluses = true; pInp.computeEnemySiteSurpluses = true;
                pInp.grids.push_back(makeGrid(W, H, [](int, int) { return 1; }));
                ProductionUnitTemplate infT = makeAvTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF, 1, 1, 0, true, false, {55.0});
                infT.gridId = 0; infT.canCapture = true; infT.captureRate = CAP_FULL;
                pInp.templates = {infT};
                pInp.sites = {
                    {.tile = {0, 0}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}, .ownerIncome = 10'000'000},
                    {.tile = {11, 0}, .owner = OwnerSign::Enemy, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}, .ownerIncome = 10'000'000},
                };
                pInp.properties = {
                    {.tile = {TOWER_X, 0}, .income = 0, .owner = OwnerSign::Neutral, .offensiveBonus = AURA_PCT},
                };
                const UnifiedProductionModel pMdl(pInp);
                const MilliFunds singleSideAuraT3 = pMdl.combatBonusCaptureValue({TOWER_X, 0}, 3, HORIZON_NR, false, false);
                const MilliFunds enemySideAuraT3 = pMdl.combatBonusCaptureValue({TOWER_X, 0}, 3, HORIZON_NR, true, false);
                // Also verify asymmetric-income aura fallback uses each side's own income (V(swap) == -V).
                ProductionModelInput pAsym = pInp;
                pAsym.nextTurnIncome = 12'000'000;
                pAsym.sites[0].ownerIncome = 12'000'000;
                pAsym.sites[1].ownerIncome = 4'000'000;
                const UnifiedProductionModel pAsymMdl(pAsym);
                const MilliFunds asymOwn = pAsymMdl.combatBonusCaptureValue({TOWER_X, 0}, 3, HORIZON_NR, false, false);
                const MilliFunds asymEn = pAsymMdl.combatBonusCaptureValue({TOWER_X, 0}, 3, HORIZON_NR, true, false);
                const auto evalAt = [&](TilePoint fPos, bool plainTown) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    auto pF = makePawn(ID_F1, fPos, MP_INF, COST_INF, false, false, 0, 0);
                    pF.capper = true;
                    auto pE = makePawn(ID_E1, {10, 0}, MP_INF, COST_INF, true, false, 0, 0);
                    pE.capper = true;
                    loc->units = {pF, pE};
                    loc->weapon = [](int, int, int) { return 0.0; };
                    KnownUnit kF = makeKnown(fPos, 0, MP_INF, 1, 1, false, true, false);
                    kF.canCapture = true; kF.captureRate = CAP_FULL;
                    KnownUnit kE = makeKnown({10, 0}, 1, MP_INF, 1, 1, false, true, false);
                    kE.canCapture = true; kE.captureRate = CAP_FULL;
                    const auto know = BattlefieldKnowledge::forTest(W, H, {kF, kE});
                    PropertyFacts pProp = makeProp(TOWER_X, 0, NO_OWNER);
                    if (!plainTown)
                    {
                        pProp.baseIncome = 0; pProp.incomePerTurn = 0; pProp.rawIncomePerTurn = 0;
                    }
                    const std::vector<PropertyFacts> props{pProp};
                    PropertyStockField field = PropertyStockDiagnosticFixture::line({
                        .width = W, .horizon = HORIZON_NR, .points = CAP_POINTS, .rate = CAP_FULL,
                        .movementPoints = MP_INF, .rowX = fPos.x, .carried = 0,
                        .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                        .columns = {{.x = TOWER_X, .income = plainTown ? INC_CITY : 0, .owner = OwnerSign::Neutral}}});
                    PropertyStockDiagnosticFixture::addEnemyRow(field, 1, 10, MP_INF, CAP_FULL);
                    const auto built = buildProb(
                        8470 + static_cast<std::uint64_t>(fPos.x) + (plainTown ? 20 : 0), {{ID_F1, fPos}, {ID_E1, {10, 0}}},
                        {{0, ID_F1, {makePosCand(0, fPos, fPos, COST_INF)}}}, {0});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn(), &pMdl);
                    const UnifiedTeamScore sc = ev.evaluate(std::array<int, 1>{0});
                    return sc.postReplyStock;
                };
                // Enemy at x=10 arrives x=6 in 2 turns (finishes t=3). Friendly at x=1 loses race (t=4), at x=3 wins (t=3).
                // Jump must be <= ourGain + enemyGain (1x, never 2x) for BOTH neutral strategic aura AND neutral plain Town.
                const MilliFunds stkLose = evalAt({1, 0}, false);
                const MilliFunds stkWin = evalAt({3, 0}, false);
                const MilliFunds jump = stkWin - stkLose;
                const MilliFunds maxExact1xJump = singleSideAuraT3 + enemySideAuraT3;
                const MilliFunds townLose = evalAt({1, 0}, true);
                const MilliFunds townWin = evalAt({3, 0}, true);
                const MilliFunds townJump = townWin - townLose;
                const MilliFunds maxExactTown1xJump = 2 * INC_CITY * (HORIZON_NR - 3);
                expect(singleSideAuraT3 > 0 && singleSideAuraT3 == enemySideAuraT3 && asymOwn > asymEn &&
                       jump > 0 && jump <= maxExact1xJump &&
                       townJump > 0 && townJump <= maxExactTown1xJump,
                       "v5.14(h) Law 5: neutral strategic & plain-town races shift by 1x (zero 2x double-count) and asymmetric aura fallback is symmetric");
            }

            // Law 11 (#1426): Pre-F1 HQ terminal proof & zero firedInE0 bait bypass.
            {
                static constexpr int W = 10, H = 1, HORIZON_HQ = 8;
                static constexpr qint32 ID_F1 = 8481, ID_E1 = 8482;
                // Subcase 11a: Enemy Inf already on own HQ (0,0) with carried=10 finishes HQ in E0 BEFORE Turn-1 F1 Tank at (5,0) can kill it.
                {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    auto pTank = makePawn(ID_F1, {5, 0}, MP_TANK, COST_TANK, false, false, 0, 0);
                    auto pEInf = makePawn(ID_E1, {0, 0}, MP_INF, COST_INF, true, false, 0, 0);
                    pEInf.capper = true;
                    loc->units = {pTank, pEInf};
                    loc->weapon = [](int a, int b, int) { return (a == 0 && b == 1) ? 105.0 : 0.0; };
                    loc->defense = [](int, TilePoint pt) { return TerrainDefenseRule{pt.x == 0 ? 4 : 0, 10, true}; };
                    KnownUnit kF = makeKnown({5, 0}, 0, MP_TANK, 1, 1, true, true, false);
                    KnownUnit kE = makeKnown({0, 0}, 1, MP_INF, 1, 1, false, true, false);
                    kE.canCapture = true; kE.captureRate = CAP_FULL; kE.capturePoints = CAP_FULL;
                    const auto know = BattlefieldKnowledge::forTest(W, H, {kF, kE});
                    PropertyFacts hq = makeProp(0, 0, 0, false, ObjectiveKind::Headquarters);
                    PropertyStockField field = PropertyStockDiagnosticFixture::line({
                        .width = W, .horizon = HORIZON_HQ, .points = CAP_POINTS, .rate = CAP_FULL,
                        .movementPoints = MP_INF, .rowX = 5, .carried = 0,
                        .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                        .columns = {{.x = 0, .income = INC_CITY, .owner = OwnerSign::Ours}}});
                    const auto built = buildProb(
                        8481, {{ID_F1, {5, 0}}, {ID_E1, {0, 0}}},
                        {{0, ID_F1, {makePosCand(0, {5, 0}, {5, 0}, COST_TANK)}}}, {0});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    const std::vector<PropertyFacts> hqProps{hq};
                    UnifiedTeamEvaluator ev(*built.problem, know, field, hqProps, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const UnifiedTeamScore sc = ev.evaluate(std::array<int, 1>{0});
                    expect(std::get<0>(sc.worstHqRank) == TerminalClass::ForcedLoss,
                           "v5.14(h2) Law 11a: pre-F1 E0 enemy HQ completion proves ForcedLoss despite Turn-1 F1 Tank lethal");
                }
                // Subcase 11b: Enemy Inf adjacent to vacant own HQ (0,0) firing 1-HP bait at (2,0) in E0 cannot bypass HQ ForcedLoss.
                {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    auto pBait = makePawn(ID_F1, {2, 0}, MP_INF, COST_INF, false, false, 0, 0);
                    pBait.realHp = 1.0; pBait.capper = true;
                    auto pEInf = makePawn(ID_E1, {1, 0}, MP_INF, COST_INF, true, false, 0, 0);
                    pEInf.capper = true;
                    loc->units = {pBait, pEInf};
                    loc->weapon = [](int a, int b, int) { return (a == 1 && b == 0) ? 55.0 : 0.0; };
                    loc->defense = [](int, TilePoint pt) { return TerrainDefenseRule{pt.x == 0 ? 4 : 0, 10, true}; };
                    KnownUnit kF = makeKnown({2, 0}, 0, MP_INF, 1, 1, false, true, false);
                    kF.hpRounded = 1; kF.canCapture = true; kF.captureRate = CAP_FULL;
                    KnownUnit kE = makeKnown({1, 0}, 1, MP_INF, 1, 1, true, true, false);
                    kE.canCapture = true; kE.captureRate = CAP_FULL;
                    const auto know = BattlefieldKnowledge::forTest(W, H, {kF, kE});
                    PropertyFacts hq = makeProp(0, 0, 0, false, ObjectiveKind::Headquarters);
                    PropertyFacts ownCity = makeProp(9, 0, 0);
                    PropertyStockField field = PropertyStockDiagnosticFixture::line({
                        .width = W, .horizon = HORIZON_HQ, .points = CAP_POINTS, .rate = CAP_FULL,
                        .movementPoints = MP_INF, .rowX = 2, .carried = 0,
                        .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                        .columns = {{.x = 0, .income = INC_CITY, .owner = OwnerSign::Ours}}});
                    const auto built = buildProb(
                        8482, {{ID_F1, {2, 0}}, {ID_E1, {1, 0}}},
                        {{0, ID_F1, {makePosCand(0, {2, 0}, {2, 0}, COST_INF)}}}, {0});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    const std::vector<PropertyFacts> hqProps{hq, ownCity};
                    UnifiedTeamEvaluator ev(*built.problem, know, field, hqProps, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const UnifiedTeamScore sc = ev.evaluate(std::array<int, 1>{0});
                    expect(std::get<0>(sc.worstHqRank) == TerminalClass::ForcedLoss && sc.ownCaptureRisk > 0,
                           "v5.14(h2) Law 11b: E0 bait firing never suppresses enemy HQ ForcedLoss or ownCaptureRisk");
                }
            }

            // Law 12 (#1426): Turn-0 friendly occupancy on own HQ must NOT zero travel >= 2 HQ risk.
            {
                static constexpr int W = 16, H = 3, HORIZON_12 = 10;
                static constexpr qint32 ID_F1 = 8483, ID_E1 = 8484;
                const auto evalHqRiskAt = [&](TilePoint fDest) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    auto pF = makePawn(ID_F1, {0, 1}, MP_INF, COST_INF, false, false, 0, 0);
                    pF.capper = true;
                    auto pE = makePawn(ID_E1, {12, 1}, MP_INF, COST_INF, true, false, 0, 0);
                    pE.capper = true;
                    loc->units = {pF, pE};
                    loc->weapon = [](int, int, int) { return 0.0; };
                    KnownUnit kF = makeKnown({0, 1}, 0, MP_INF, 1, 1, false, true, false);
                    kF.canCapture = true; kF.captureRate = CAP_FULL;
                    KnownUnit kE = makeKnown({12, 1}, 1, MP_INF, 1, 1, false, true, false);
                    kE.canCapture = true; kE.captureRate = CAP_FULL;
                    const auto know = BattlefieldKnowledge::forTest(W, H, {kF, kE});
                    PropertyFacts hq = makeProp(0, 1, 0, false, ObjectiveKind::Headquarters);
                    PropertyFacts ownCity = makeProp(0, 0, 0);
                    PropertyFacts nFac = makeProp(2, 0, NO_OWNER, true);
                    PropertyStockField field = PropertyStockDiagnosticFixture::line({
                        .width = W, .horizon = HORIZON_12, .points = CAP_POINTS, .rate = CAP_FULL,
                        .movementPoints = MP_INF, .rowX = 0, .carried = 0,
                        .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                        .columns = {{.x = 2, .income = INC_CITY, .owner = OwnerSign::Neutral}}});
                    PropertyStockDiagnosticFixture::addEnemyRow(field, 1, 12, MP_INF, CAP_FULL);
                    const auto built = buildProb(
                        8483 + static_cast<std::uint64_t>(fDest.x), {{ID_F1, {0, 1}}, {ID_E1, {12, 1}}},
                        {{0, ID_F1, {makePosCand(0, {0, 1}, fDest, COST_INF)}}}, {0});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    const std::vector<PropertyFacts> hqProps{hq, ownCity, nFac};
                    UnifiedTeamEvaluator ev(*built.problem, know, field, hqProps, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    return ev.evaluate(std::array<int, 1>{0}).ownCaptureRisk;
                };
                const MilliFunds riskOnHq = evalHqRiskAt({0, 1});
                const MilliFunds riskOffHq = evalHqRiskAt({2, 0});
                expect(riskOnHq > 0 && riskOnHq == riskOffHq,
                       "v5.14(h2) Law 12: standing on own HQ at Turn 0 does not erase travel >= 2 HQ risk");
            }

            // Law 13 (#1426): Strict 1:1 ally/enemy mirror on E1+/F1+ neutral stock defender blocking.
            {
                static constexpr int W = 14, H = 1, HORIZON_13 = 8;
                static constexpr qint32 ID_F_INF = 8485, ID_F_TNK = 8486, ID_E_INF = 8487, ID_E_TNK = 8488;
                const auto evalMirroredStock = [&](bool withOurTank) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    auto pFInf = makePawn(ID_F_INF, {1, 0}, MP_INF, COST_INF, false, false, 0, 0);
                    pFInf.capper = true;
                    auto pFTnk = makePawn(ID_F_TNK, {8, 0}, MP_TANK, COST_TANK, false, false, 0, 0);
                    auto pEInf = makePawn(ID_E_INF, {12, 0}, MP_INF, COST_INF, true, false, 0, 0);
                    pEInf.capper = true;
                    auto pETnk = makePawn(ID_E_TNK, {5, 0}, MP_TANK, COST_TANK, true, false, 0, 0);
                    if (withOurTank)
                        loc->units = {pFInf, pFTnk, pEInf, pETnk};
                    else
                        loc->units = {pFInf, pEInf, pETnk};
                    loc->weapon = [withOurTank](int a, int b, int) {
                        if (withOurTank)
                        {
                            if (a == 1 && b == 2) return 105.0;
                            if (a == 3 && b == 0) return 105.0;
                        }
                        else if (a == 2 && b == 0)
                        {
                            return 105.0;
                        }
                        return 0.0;
                    };
                    KnownUnit kFInf = makeKnown({1, 0}, 0, MP_INF, 1, 1, false, true, false);
                    kFInf.canCapture = true; kFInf.captureRate = CAP_FULL;
                    KnownUnit kFTnk = makeKnown({8, 0}, 0, MP_TANK, 1, 1, true, true, false);
                    KnownUnit kEInf = makeKnown({12, 0}, 1, MP_INF, 1, 1, false, true, false);
                    kEInf.canCapture = true; kEInf.captureRate = CAP_FULL;
                    KnownUnit kETnk = makeKnown({5, 0}, 1, MP_TANK, 1, 1, true, true, false);
                    const auto know = withOurTank
                        ? BattlefieldKnowledge::forTest(W, H, {kFInf, kFTnk, kEInf, kETnk})
                        : BattlefieldKnowledge::forTest(W, H, {kFInf, kEInf, kETnk});
                    const std::vector<PropertyFacts> props{makeProp(4, 0, NO_OWNER), makeProp(9, 0, NO_OWNER)};
                    PropertyStockField field = PropertyStockDiagnosticFixture::line({
                        .width = W, .horizon = HORIZON_13, .points = CAP_POINTS, .rate = CAP_FULL,
                        .movementPoints = MP_INF, .rowX = 1, .carried = 0,
                        .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                        .columns = {{.x = 4, .income = INC_CITY, .owner = OwnerSign::Neutral},
                                    {.x = 9, .income = INC_CITY, .owner = OwnerSign::Neutral}}});
                    PropertyStockDiagnosticFixture::addEnemyRow(field, withOurTank ? 2 : 1, 12, MP_INF, CAP_FULL);
                    const auto built = withOurTank
                        ? buildProb(8485, {{ID_F_INF, {1, 0}}, {ID_F_TNK, {8, 0}}, {ID_E_INF, {12, 0}}, {ID_E_TNK, {5, 0}}},
                                    {{0, ID_F_INF, {makePosCand(0, {1, 0}, {1, 0}, COST_INF)}},
                                     {1, ID_F_TNK, {makePosCand(0, {8, 0}, {8, 0}, COST_TANK)}}}, {0, 1})
                        : buildProb(8486, {{ID_F_INF, {1, 0}}, {ID_E_INF, {12, 0}}, {ID_E_TNK, {5, 0}}},
                                    {{0, ID_F_INF, {makePosCand(0, {1, 0}, {1, 0}, COST_INF)}}}, {0});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const UnifiedTeamScore sc = withOurTank
                        ? ev.evaluate(std::array<int, 2>{0, 0})
                        : ev.evaluate(std::array<int, 1>{0});
                    return sc.postReplyStock;
                };
                // Without our Tank, enemy Tank blocks our neutral (4,0) while enemy captures (9,0) -> negative stock.
                // With our mirrored Tank at (8,0), our Tank symmetrically blocks enemy neutral (9,0) -> postReplyStock == 0.
                const MilliFunds stkAsym = evalMirroredStock(false);
                const MilliFunds stkSym = evalMirroredStock(true);
                expect(stkAsym < 0 && stkSym == 0,
                       "v5.14(h2) Law 13: mirrored F1+/E1+ neutral stock defender blocking yields exact ownVal - enemyVal == 0");
            }

            // Law 14 (#1426): Production evaluateCapperGain blocks enemy cities defended by 2-turn lethal non-1-shot units (75% Tank).
            {
                static constexpr int W = 8, H = 2, HORIZON_14 = 10;
                ProductionModelInput inp;
                inp.width = W; inp.height = H; inp.horizonTurns = HORIZON_14;
                inp.currentFunds = COST_INF; inp.nextTurnIncome = COST_INF;
                inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                inp.grids.push_back(makeGrid(W, H, [](int, int) { return 1; }));
                ProductionUnitTemplate infT = makeAvTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF, 1, 1, 0, true, false, {5.0});
                infT.gridId = 0; infT.canCapture = true; infT.captureRate = CAP_FULL;
                infT.enemyFirstStrikeVsMe = {75.0};
                inp.templates = {infT};
                inp.sites = {{.tile = {0, 0}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}}};
                inp.properties = {{.tile = {3, 0}, .income = INC_CITY, .owner = OwnerSign::Enemy, .defenseStars = 3}};
                inp.enemies = {{.tile = {3, 0}, .gridId = 0, .replacementCost = COST_TANK, .hp = 10.0, .movementPoints = MP_TANK, .minRange = 1, .maxRange = 1, .initialFriendlyCoverage = 0.0}};
                inp.friendlyCombatUnits = {{.tile = {0, 1}, .gridId = 0, .movementPoints = 4, .liveCapital = 4'000'000, .replacementCost = 4'000'000}};
                inp.totalFriendlyCombatCapital = 4'000'000;
                const std::array<TilePoint, 1> openSite{{{0, 0}}};
                const UnifiedProductionModel mdlUncov(inp);
                const ProductionPlan planUncov = mdlUncov.planBuilds(openSite, COST_INF, {}, nullptr);
                MilliFunds capUncov = 0;
                for (const auto & o : planUncov.orders)
                    capUncov += o.capperGain;
                ProductionModelInput inpCov = inp;
                inpCov.enemies[0].initialFriendlyCoverage = 1.0;
                const UnifiedProductionModel mdlCov(inpCov);
                const ProductionPlan planCov = mdlCov.planBuilds(openSite, COST_INF, {}, nullptr);
                MilliFunds capCov = 0;
                for (const auto & o : planCov.orders)
                    capCov += o.capperGain;
                expect(capUncov == 0 && capCov > 0,
                       "v5.14(h2) Law 14: 2-turn lethal non-1-shot defender (75% Tank on 3-star city) blocks Infantry capperGain until covered");
            }

            // Law 15 (#1432/#1434): Loaded sea transport requires physical dock+unload+walk; never routes boat onto Harbour to chain home island.
            {
                static constexpr int W = 10, H = 3, HORIZON_15 = 8;
                static constexpr qint32 ID_SUB = 8491, ID_BOAT = 8492, ID_ECARGO = 8493;
                const auto evalBoatRisk = [&](bool allowDockUnload, TilePoint subDest) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    // Grid 0 = Foot (land cols 0..1 + harbour (2,1)), Grid 1 = Sea (cols 3..9 + harbour (2,1)).
                    loc->grids = {
                        makeGrid(W, H, [](int x, int y) { return (x <= 1 || (x == 2 && y == 1)) ? 1 : IMPASSABLE_COST; }),
                        makeGrid(W, H, [](int x, int y) { return (x >= 3 || (x == 2 && y == 1)) ? 1 : IMPASSABLE_COST; }),
                    };
                    auto pSub = makePawn(ID_SUB, {2, 1}, 5, COST_SUB, false, false, 1, 1);
                    auto pBoat = makePawn(ID_BOAT, {6, 1}, MP_BOAT, COST_BOAT, true, false, 1, 1);
                    pBoat.hasNativeWeapon = false;
                    pBoat.transportCapacity = true;
                    pBoat.loadingPlace = 2;
                    pBoat.loadedUnitCount = 1;
                    pBoat.loadedCargoKis = {2};
                    pBoat.loadedCargoCost = COST_INF;
                    auto pCargo = makePawn(ID_ECARGO, {6, 1}, MP_INF, COST_INF, true, false, 0, 0);
                    pCargo.present = false;
                    pCargo.capper = true;
                    pCargo.carrierKnowledgeIndex = 1;
                    pCargo.cargoSlotIndex = 0;
                    loc->units = {pSub, pBoat, pCargo};
                    loc->weapon = [](int, int, int) { return 0.0; };
                    std::vector<std::uint8_t> unloadMask(static_cast<std::size_t>(W * H), 0);
                    if (allowDockUnload)
                        unloadMask[static_cast<std::size_t>(1 * W + 2)] = 1;
                    loc->transportUnloadTerrainMask.emplace(1, std::move(unloadMask));
                    KnownUnit kSub = makeKnown({2, 1}, 0, 5, 1, 1, false, true, false);
                    KnownUnit kBoat = makeKnown({6, 1}, 1, MP_BOAT, 0, 0, false, false, false);
                    KnownUnit kCargo = makeKnown({6, 1}, 1, MP_INF, 1, 1, false, true, false);
                    kCargo.canCapture = true; kCargo.captureRate = CAP_FULL; kCargo.carrier = 1;
                    const auto know = BattlefieldKnowledge::forTest(W, H, {kSub, kBoat, kCargo});
                    PropertyFacts hq = makeProp(0, 1, 0, false, ObjectiveKind::Headquarters);
                    PropertyFacts harbour = makeProp(2, 1, 0, true);
                    const std::vector<PropertyFacts> props{hq, harbour};
                    const auto built = buildProb(
                        8491 + static_cast<std::uint64_t>(subDest.x) + (allowDockUnload ? 20 : 0),
                        {{ID_SUB, {2, 1}}, {ID_BOAT, {6, 1}}, {NO_UNIT, INVALID_TILE}},
                        {{0, ID_SUB, {makePosCand(0, {2, 1}, subDest, COST_SUB)}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, makeEmptyField(W), props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const UnifiedTeamScore sc = ev.evaluate(std::array<int, 1>{0});
                    return sc.valid ? -sc.transportValue : -1;
                };
                const MilliFunds noDockRisk = evalBoatRisk(false, {5, 1});
                const MilliFunds dockOnHarbour = evalBoatRisk(true, {2, 1});
                const MilliFunds dockVacated = evalBoatRisk(true, {5, 1});
                const std::string l15Msg = "v5.14(h2) Law 15: loaded sea transport requires valid dock+unload+walk and Turn-0 Harbour occupancy does not erase E1+ risk"
                    " [noDock=" + std::to_string(noDockRisk) + " onH=" + std::to_string(dockOnHarbour) +
                    " vac=" + std::to_string(dockVacated) + "]";
                expect(noDockRisk == 0 && dockOnHarbour > 0 && dockVacated >= dockOnHarbour &&
                       dockVacated < dockOnHarbour * 2,
                       l15Msg.c_str());
            }

            // Law 16 (#1432/#1434): Slower direct striker approaching faster unarmed transport never drops forwardCoverage on F1 entry.
            {
                static constexpr int W = 20, H = 3, HORIZON_16 = 8, SUB_MP = 5;
                static constexpr qint32 ID_SUB = 8494, ID_BOAT = 8495;
                const auto evalFwdAt = [&](TilePoint subDest) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    auto pSub = makePawn(ID_SUB, {2, 1}, SUB_MP, COST_SUB, false, false, 0, 0);
                    auto pBoat = makePawn(ID_BOAT, {8, 1}, MP_BOAT, COST_BOAT, true, false, 0, 0);
                    loc->units = {pSub, pBoat};
                    loc->weapon = [](int a, int b, int) { return (a == 0 && b == 1) ? 95.0 : 0.0; };
                    KnownUnit kSub = makeKnown({2, 1}, 0, SUB_MP, 1, 1, true, true, false);
                    KnownUnit kBoat = makeKnown({8, 1}, 1, MP_BOAT, 0, 0, false, false, false);
                    const auto know = BattlefieldKnowledge::forTest(W, H, {kSub, kBoat});
                    const auto built = buildProb(
                        8494 + static_cast<std::uint64_t>(subDest.x), {{ID_SUB, {2, 1}}, {ID_BOAT, {8, 1}}},
                        {{0, ID_SUB, {makePosCand(0, {2, 1}, subDest, COST_SUB)}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, makeEmptyField(W), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    return ev.evaluate(std::array<int, 1>{0}).forwardCoverage;
                };
                const MilliFunds fwdIdleFar = evalFwdAt({2, 1});
                const MilliFunds fwdApproachF1 = evalFwdAt({6, 1});
                expect(fwdApproachF1 >= fwdIdleFar,
                       "v5.14(h2) Law 16: slower direct striker entering F1 range of faster unarmed transport suffers zero forwardCoverage cliff");
            }

            // Law 17 (#1432/#1433/#1434): BEAD ISLANDS paid-ferry bound parity, Wave-0->Wave-1 staging, and E0-only spawnPadWindow.
            {
                static constexpr int W = 12, H = 3, HORIZON_17 = 10;
                static constexpr MilliFunds FUNDS_16K = 16'000'000, FUNDS_8K = 8'000'000;
                const auto makeIslandInput = [&](MilliFunds funds, MilliFunds nextInc) {
                    ProductionModelInput inp;
                    inp.width = W; inp.height = H; inp.horizonTurns = HORIZON_17;
                    inp.currentFunds = funds; inp.nextTurnIncome = nextInc;
                    inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                    // Grid 0 = Foot (home cols 0..2 + island cols 7..11), Grid 1 = Sea (cols 3..6 + harbour (2,1) + beach (7,1)).
                    inp.grids = {
                        makeGrid(W, H, [](int x, int) { return (x <= 2 || x >= 7) ? 1 : IMPASSABLE_COST; }),
                        makeGrid(W, H, [](int x, int y) { return ((x >= 3 && x <= 6) || (x == 2 && y == 1) || (x == 7 && y == 1)) ? 1 : IMPASSABLE_COST; }),
                    };
                    ProductionUnitTemplate infT = makeAvTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF, 1, 1, -1, true, true, {55.0, 0.0});
                    infT.gridId = 0; infT.captureRate = CAP_FULL;
                    ProductionUnitTemplate boatT = makeAvTmpl(QStringLiteral("BLACK_BOAT"), COST_BOAT, MP_BOAT, 0, 0, -1, false, false, {0.0, 0.0});
                    boatT.gridId = 1; boatT.isTransporter = true; boatT.loadingPlace = 2;
                    boatT.unitType = static_cast<std::int32_t>(GameEnums::UnitType_Naval);
                    boatT.transportableTemplateIndices = {0}; boatT.hasExplicitTransportList = true;
                    boatT.refreshesTransportPassengersAtDawn = false;
                    boatT.dailyFuelBurn = 1;
                    std::vector<std::uint8_t> dockMask(static_cast<std::size_t>(W * H), 0);
                    dockMask[static_cast<std::size_t>(1 * W + 2)] = 1;
                    dockMask[static_cast<std::size_t>(1 * W + 7)] = 1;
                    boatT.canLoadAtCell = dockMask;
                    boatT.canUnloadAtCell = dockMask;
                    inp.templates = {infT, boatT};
                    inp.sites = {
                        {.tile = {2, 1}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("HARBOUR"), .buildableTemplateIndices = {1}},
                        {.tile = {0, 0}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}},
                        {.tile = {2, 2}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}},
                    };
                    inp.properties = {
                        {.tile = {8, 1}, .income = INC_CITY, .owner = OwnerSign::Neutral},
                        {.tile = {10, 1}, .income = INC_CITY, .owner = OwnerSign::Neutral},
                        {.tile = {11, 1}, .income = INC_CITY, .owner = OwnerSign::Neutral},
                    };
                    return inp;
                };
                const std::array<TilePoint, 3> openSites{{{2, 1}, {0, 0}, {2, 2}}};
                // 17a: $16k Wave-0 paid-ferry matches disableSearchBounds=true bit-identically and buys BLACK_BOAT + 2x INFANTRY with capperGain > 0.
                const ProductionModelInput inp16 = makeIslandInput(FUNDS_16K, FUNDS_8K);
                ProductionModelInput inp16Off = inp16;
                inp16Off.disableSearchBounds = true;
                const ProductionPlan p16On = UnifiedProductionModel(inp16).planBuilds(openSites, FUNDS_16K);
                const ProductionPlan p16Off = UnifiedProductionModel(inp16Off).planBuilds(openSites, FUNDS_16K);
                int boatCnt16 = 0, infCnt16 = 0;
                MilliFunds infCapGain16 = 0;
                for (const auto & o : p16On.orders)
                {
                    if (o.unitId == QStringLiteral("BLACK_BOAT")) ++boatCnt16;
                    if (o.unitId == QStringLiteral("INFANTRY")) { ++infCnt16; infCapGain16 += o.capperGain; }
                }
                // 17b: $8k Day-1 stages INFANTRY for Wave-1 BLACK_BOAT instead of hoarding $8k idle.
                const ProductionModelInput inp8 = makeIslandInput(FUNDS_8K, FUNDS_8K);
                const ProductionPlan p8 = UnifiedProductionModel(inp8).planBuilds(openSites, FUNDS_8K);
                int infCnt8 = 0;
                for (const auto & o : p8.orders)
                    if (o.unitId == QStringLiteral("INFANTRY")) ++infCnt8;
                // 17c: Distant enemy naval killer (4 turns away) does not block spawn-pad staging; adjacent E0 killer (1 turn away) does.
                ProductionModelInput inpDist = inp16;
                inpDist.templates[0].enemyFirstStrikeVsMe = {0.0};
                inpDist.templates[1].enemyFirstStrikeVsMe = {105.0};
                inpDist.enemies = {{.tile = {6, 1}, .gridId = 1, .replacementCost = COST_SUB, .hp = 10.0, .movementPoints = 1, .minRange = 1, .maxRange = 1}};
                const ProductionPlan pDist = UnifiedProductionModel(inpDist).planBuilds(openSites, FUNDS_16K);
                bool distBuysBoat = false;
                for (const auto & o : pDist.orders)
                    if (o.unitId == QStringLiteral("BLACK_BOAT")) distBuysBoat = true;
                ProductionModelInput inpAdj = inpDist;
                inpAdj.enemies[0].tile = {3, 1};
                const ProductionPlan pAdj = UnifiedProductionModel(inpAdj).planBuilds(openSites, FUNDS_16K);
                bool adjBuysBoat = false;
                for (const auto & o : pAdj.orders)
                    if (o.unitId == QStringLiteral("BLACK_BOAT")) adjBuysBoat = true;
                // 17d: 1-Factory + 1-Harbour island maintains exact bound-on == bound-off parity at $16k and $8k.
                ProductionModelInput inp1F16 = inp16;
                inp1F16.sites.pop_back();
                ProductionModelInput inp1F16Off = inp1F16;
                inp1F16Off.disableSearchBounds = true;
                const std::array<TilePoint, 2> openSites1F{{{2, 1}, {0, 0}}};
                const ProductionPlan p1F16On = UnifiedProductionModel(inp1F16).planBuilds(openSites1F, FUNDS_16K);
                const ProductionPlan p1F16Off = UnifiedProductionModel(inp1F16Off).planBuilds(openSites1F, FUNDS_16K);
                ProductionModelInput inp1F8 = inp1F16;
                inp1F8.currentFunds = FUNDS_8K;
                ProductionModelInput inp1F8Off = inp1F8;
                inp1F8Off.disableSearchBounds = true;
                const ProductionPlan p1F8On = UnifiedProductionModel(inp1F8).planBuilds(openSites1F, FUNDS_8K);
                const ProductionPlan p1F8Off = UnifiedProductionModel(inp1F8Off).planBuilds(openSites1F, FUNDS_8K);
                expect(p16On.totalValue == p16Off.totalValue && boatCnt16 == 1 && infCnt16 == 2 && infCapGain16 > 0 &&
                       infCnt8 >= 1 && distBuysBoat && !adjBuysBoat &&
                       p1F16On.totalValue == p1F16Off.totalValue && p1F8On.totalValue == p1F8Off.totalValue,
                       "v5.14(h2) Law 17: island paid-ferry bound parity (2F+1H & 1F+1H), Wave-0->Wave-1 capper staging, and E0-only spawnPadWindow");
            }

            // Law 18 (#1432/#1434): Mirrored sequential neutral chains preserve ownVal == enemyVal == 0 and smooth ownedStrategicBaseline.
            {
                static constexpr int W = 16, H = 5, HORIZON_18 = 10;
                static constexpr qint32 ID_F1 = 8496, ID_E1 = 8497;
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W; loc->height = H;
                loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                auto pF = makePawn(ID_F1, {0, 0}, MP_INF, COST_INF, false, false, 0, 0);
                pF.capper = true;
                auto pE = makePawn(ID_E1, {15, 0}, MP_INF, COST_INF, true, false, 0, 0);
                pE.capper = true;
                loc->units = {pF, pE};
                loc->weapon = [](int, int, int) { return 0.0; };
                KnownUnit kF = makeKnown({0, 0}, 0, MP_INF, 1, 1, false, true, false);
                kF.canCapture = true; kF.captureRate = CAP_FULL;
                KnownUnit kE = makeKnown({15, 0}, 1, MP_INF, 1, 1, false, true, false);
                kE.canCapture = true; kE.captureRate = CAP_FULL;
                const auto know = BattlefieldKnowledge::forTest(W, H, {kF, kE});
                // Symmetric 2-city sequential chains (distant factories silence zeroFactoryRelayDelta without blocking y=0 cities).
                const std::vector<PropertyFacts> props{
                    makeProp(2, 0, NO_OWNER), makeProp(4, 0, NO_OWNER),
                    makeProp(9, 0, NO_OWNER), makeProp(11, 0, NO_OWNER),
                    makeProp(0, 4, 0, true), makeProp(15, 4, 1, true)};
                PropertyStockField field = PropertyStockDiagnosticFixture::line({
                    .width = W, .horizon = HORIZON_18, .points = CAP_POINTS, .rate = CAP_FULL,
                    .movementPoints = MP_INF, .rowX = 0, .carried = 0,
                    .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                    .columns = {{.x = 2, .income = INC_CITY, .owner = OwnerSign::Neutral},
                                {.x = 4, .income = INC_CITY, .owner = OwnerSign::Neutral},
                                {.x = 9, .income = INC_CITY, .owner = OwnerSign::Neutral},
                                {.x = 11, .income = INC_CITY, .owner = OwnerSign::Neutral}}});
                PropertyStockDiagnosticFixture::addEnemyRow(field, 1, 15, MP_INF, CAP_FULL);
                const auto built = buildProb(
                    8496, {{ID_F1, {0, 0}}, {ID_E1, {15, 0}}},
                    {{0, ID_F1, {makePosCand(0, {0, 0}, {0, 0}, COST_INF)}}}, {0});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, know, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                const UnifiedTeamScore sc = ev.evaluate(std::array<int, 1>{0});
                // Adding a 2nd chained city on enemy's side must drop postReplyStock by the exact 2nd-city sequential income.
                PropertyStockField field1 = PropertyStockDiagnosticFixture::line({
                    .width = W, .horizon = HORIZON_18, .points = CAP_POINTS, .rate = CAP_FULL,
                    .movementPoints = MP_INF, .rowX = 0, .carried = 0,
                    .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                    .columns = {{.x = 2, .income = INC_CITY, .owner = OwnerSign::Neutral},
                                {.x = 4, .income = INC_CITY, .owner = OwnerSign::Neutral},
                                {.x = 11, .income = INC_CITY, .owner = OwnerSign::Neutral}}});
                PropertyStockDiagnosticFixture::addEnemyRow(field1, 1, 15, MP_INF, CAP_FULL);
                const std::vector<PropertyFacts> props1{
                    makeProp(2, 0, NO_OWNER), makeProp(4, 0, NO_OWNER),
                    makeProp(11, 0, NO_OWNER), makeProp(0, 4, 0, true), makeProp(15, 4, 1, true)};
                std::int64_t work1 = TEST_WORK; loc->workLeft = &work1;
                UnifiedTeamEvaluator ev1(*built.problem, know, field1, props1, *loc, board, 1, work1, neutralHqFn(), zeroSlotsFn());
                const UnifiedTeamScore sc1 = ev1.evaluate(std::array<int, 1>{0});
                const std::string l18Msg = "v5.14(h2) Law 18: mirrored 2-city sequential neutral chains yield exact 2nd-city enemy parity [2city=" +
                    std::to_string(sc.postReplyStock) + " 1city=" + std::to_string(sc1.postReplyStock) + "]";
                expect(sc.postReplyStock == 0 && sc1.postReplyStock > sc.postReplyStock, l18Msg.c_str());
            }

            // Law 19 (#1456): Non-lethal overmatch must not erase defenders or trigger ownCaptureRisk cliffs; lethal overmatch still removes defenders.
            {
                static constexpr int W = 16, H = 3, HORIZON_19 = 10;
                static constexpr qint32 ID_F1 = 8498, ID_F2 = 8499, ID_E1 = 8500, ID_E2 = 8501, ID_E3 = 8502;
                const auto eval19 = [&](bool captureFac, bool lethalOvermatch) -> UnifiedTeamScore {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    auto pF1 = makePawn(ID_F1, {2, 0}, MP_INF, COST_INF, false, false, 0, 0);
                    pF1.capper = true;
                    auto pF2 = makePawn(ID_F2, {1, 0}, MP_INF, COST_INF, false, false, 0, 0);
                    pF2.capper = true;
                    auto pE1 = makePawn(ID_E1, lethalOvermatch ? TilePoint{5, 0} : TilePoint{13, 0}, MP_INF, COST_INF, true, false, 0, 0);
                    pE1.capper = true;
                    auto pE2 = makePawn(ID_E2, lethalOvermatch ? TilePoint{2, 1} : TilePoint{13, 1},
                        lethalOvermatch ? MP_TANK : MP_INF, lethalOvermatch ? COST_TANK : COST_INF, true, false, 0, 0);
                    pE2.capper = !lethalOvermatch;
                    auto pE3 = makePawn(ID_E3, lethalOvermatch ? TilePoint{1, 1} : TilePoint{13, 2},
                        lethalOvermatch ? MP_TANK : MP_INF, lethalOvermatch ? COST_TANK : COST_INF, true, false, 0, 0);
                    pE3.capper = !lethalOvermatch;
                    loc->units = {pF1, pF2, pE1, pE2, pE3};
                    static constexpr double LETHAL_DMG_19 = 120.0, NONLETHAL_DMG_19 = 30.0;
                    loc->weapon = [&](int a, int b, int) {
                        if (a >= 0 && b >= 0 && a < 5 && b < 5 && loc->units[static_cast<std::size_t>(a)].enemy != loc->units[static_cast<std::size_t>(b)].enemy)
                            return (lethalOvermatch && (a == 3 || a == 4)) ? LETHAL_DMG_19 : NONLETHAL_DMG_19;
                        return 0.0;
                    };
                    KnownUnit kF1 = makeKnown({2, 0}, 0, MP_INF, 1, 1, true, true, false);
                    kF1.canCapture = true; kF1.captureRate = CAP_FULL;
                    KnownUnit kF2 = makeKnown({1, 0}, 0, MP_INF, 1, 1, true, true, false);
                    kF2.canCapture = true; kF2.captureRate = CAP_FULL;
                    KnownUnit kE1 = makeKnown(pE1.tile, 1, MP_INF, 1, 1, true, true, false);
                    kE1.canCapture = true; kE1.captureRate = CAP_FULL;
                    KnownUnit kE2 = makeKnown(pE2.tile, 1, pE2.movement, 1, 1, true, true, false);
                    kE2.canCapture = !lethalOvermatch; kE2.captureRate = CAP_FULL;
                    KnownUnit kE3 = makeKnown(pE3.tile, 1, pE3.movement, 1, 1, true, true, false);
                    kE3.canCapture = !lethalOvermatch; kE3.captureRate = CAP_FULL;
                    const auto know = BattlefieldKnowledge::forTest(W, H, {kF1, kF2, kE1, kE2, kE3});
                    const std::vector<PropertyFacts> props{
                        makeProp(1, 0, 0, true), makeProp(4, 0, NO_OWNER, true), makeProp(14, 0, 1, true)};
                    PropertyStockField field = PropertyStockDiagnosticFixture::line({
                        .width = W, .horizon = HORIZON_19, .points = CAP_POINTS, .rate = CAP_FULL,
                        .movementPoints = MP_INF, .rowX = 2, .carried = 0,
                        .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                        .columns = {{.x = 4, .income = INC_CITY, .owner = OwnerSign::Neutral}}});
                    CandidateBundle cF1 = makePosCand(0, {2, 0}, captureFac ? TilePoint{4, 0} : TilePoint{3, 0}, COST_INF);
                    if (captureFac)
                    {
                        cF1.bundle.components.push_back(captureComponent({
                            .income = {INC_CITY, INC_CITY}, .ownerBefore = OwnerSign::Neutral,
                            .ownerAfter = OwnerSign::Ours, .turnsUntilOwned = 1}));
                    }
                    CandidateBundle cF2 = makePosCand(1, {1, 0}, {1, 0}, COST_INF);
                    const auto built = buildProb(
                        8498 + (captureFac ? 1U : 0U) + (lethalOvermatch ? 2U : 0U),
                        {{ID_F1, {2, 0}}, {ID_F2, {1, 0}}, {ID_E1, pE1.tile}, {ID_E2, pE2.tile}, {ID_E3, pE3.tile}},
                        {{0, ID_F1, {cF1}}, {1, ID_F2, {cF2}}}, {0, NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    return ev.evaluate(std::array<int, 2>{0, 0});
                };
                const UnifiedTeamScore scCap = eval19(true, false);
                const UnifiedTeamScore scWait = eval19(false, false);
                const UnifiedTeamScore scLethal = eval19(false, true);
                const std::string l19Msg = "v5.14(h3) Law 19: non-lethal overmatch preserves defender without ownCaptureRisk cliff [capRisk=" +
                    std::to_string(scCap.ownCaptureRisk) + " waitRisk=" + std::to_string(scWait.ownCaptureRisk) +
                    " capWorst=" + std::to_string(scCap.worstEconomicValue) + " waitWorst=" + std::to_string(scWait.worstEconomicValue) +
                    " lethalRisk=" + std::to_string(scLethal.ownCaptureRisk) + "]";
                expect(scCap.ownCaptureRisk == scWait.ownCaptureRisk &&
                       scCap.worstEconomicValue > scWait.worstEconomicValue &&
                       scLethal.ownCaptureRisk > scWait.ownCaptureRisk,
                       l19Msg.c_str());
            }

            // Law 20 (#1457/#1466/#1474): compact 1H+3F multi-template residual-screen unpruned oracle parity + 30-prop archipelago <1s untruncated.
            {
                static constexpr int W = 19, H = 16, HORIZON_20 = 10, BOAT_FUEL = 60, MAX_MS_20 = 1000, MAX_MS_ORACLE = 2000;
                static constexpr MilliFunds FUNDS_16K = 16'000'000, FUNDS_8K = 8'000'000, FUNDS_14K = 14'000'000, COST_MECH = 3'000'000;
                static constexpr int MP_MECH = 2;
                // Part A: compact 1H+3F multi-template (INF+MECH) + residual-screen + multi-rider exact unpruned oracle.
                {
                    static constexpr int OW = 10, OH = 5, OHORIZON = 6;
                    static constexpr std::int64_t ORACLE_WORK = 50'000'000;
                    const auto runOracleCase = [&](bool twoBeaches, int hor, const char * tag) {
                        ProductionModelInput oInp;
                        oInp.width = OW; oInp.height = OH; oInp.horizonTurns = hor;
                        oInp.currentFunds = FUNDS_14K; oInp.nextTurnIncome = FUNDS_8K;
                        oInp.friendlyDirectCapital = COST_TANK;
                        oInp.friendlyDirectVehicleCount = 1;
                        const auto oLand = [](int x, int) { return x <= 2 || x >= 6; };
                        const auto oBeach = [&](int x, int y) {
                            return (x == 2 || x == 6) && (twoBeaches ? (y == 1 || y == 3) : (y == 1));
                        };
                        oInp.grids = {
                            makeGrid(OW, OH, [&](int x, int y) { return oLand(x, y) ? 1 : IMPASSABLE_COST; }),
                            makeGrid(OW, OH, [&](int x, int y) { return (!oLand(x, y) || oBeach(x, y)) ? 1 : IMPASSABLE_COST; }),
                        };
                        ProductionUnitTemplate infT = makeAvTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF, 1, 1, -1, true, true, {55.0, 0.0});
                        infT.gridId = 0; infT.captureRate = CAP_FULL;
                        ProductionUnitTemplate mechT = makeAvTmpl(QStringLiteral("MECH"), COST_MECH, MP_MECH, 1, 1, -1, true, true, {75.0, 0.0});
                        mechT.gridId = 0; mechT.captureRate = CAP_FULL;
                        ProductionUnitTemplate boatT = makeAvTmpl(QStringLiteral("BLACK_BOAT"), COST_BOAT, MP_BOAT, 0, 0, -1, false, false, {0.0, 0.0});
                        boatT.gridId = 1; boatT.isTransporter = true; boatT.loadingPlace = 2;
                        boatT.unitType = static_cast<std::int32_t>(GameEnums::UnitType_Naval);
                        boatT.transportableTemplateIndices = {0, 1}; boatT.hasExplicitTransportList = true;
                        boatT.refreshesTransportPassengersAtDawn = false;
                        boatT.maxFuel = BOAT_FUEL; boatT.dailyFuelBurn = 1;
                        std::vector<std::uint8_t> oDock(static_cast<std::size_t>(OW * OH), 0);
                        for (int y = 0; y < OH; ++y)
                            for (int x = 0; x < OW; ++x)
                                if (oBeach(x, y))
                                    oDock[static_cast<std::size_t>(y * OW + x)] = 1;
                        boatT.canLoadAtCell = oDock; boatT.canUnloadAtCell = oDock;
                        oInp.templates = {infT, mechT, boatT};
                        oInp.sites = {
                            {.tile = {2, 1}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("HARBOUR"), .buildableTemplateIndices = {2}},
                            {.tile = {1, 1}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1}},
                            {.tile = {1, 2}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1}},
                            {.tile = {1, 3}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1}},
                        };
                        oInp.properties = {
                            {.tile = {7, 1}, .income = INC_CITY, .owner = OwnerSign::Neutral},
                            {.tile = {7, 3}, .income = INC_CITY, .owner = OwnerSign::Neutral},
                            {.tile = {8, 2}, .income = INC_CITY, .owner = OwnerSign::Neutral},
                        };
                        ProductionEnemyUnit enemyTank;
                        enemyTank.tile = {9, 2};
                        enemyTank.gridId = 0;
                        enemyTank.replacementCost = COST_TANK;
                        enemyTank.hp = 10.0;
                        enemyTank.movementPoints = MP_TANK;
                        enemyTank.minRange = 1;
                        enemyTank.maxRange = 1;
                        enemyTank.canMoveAndFire = true;
                        enemyTank.perTurnThreat = COST_TANK;
                        oInp.enemies.push_back(enemyTank);
                        ProductionModelInput oInpOff = oInp;
                        oInpOff.disableSearchBounds = true;
                        const std::array<TilePoint, 4> oSites{{{2, 1}, {1, 1}, {1, 2}, {1, 3}}};
                        std::int64_t wOn = ORACLE_WORK, wOff = ORACLE_WORK;
                        const auto to0 = std::chrono::steady_clock::now();
                        const ProductionPlan oOn = UnifiedProductionModel(oInp).planBuilds(oSites, FUNDS_14K, {}, &wOn);
                        const auto msOn = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - to0).count();
                        const auto to1 = std::chrono::steady_clock::now();
                        const ProductionPlan oOff = UnifiedProductionModel(oInpOff).planBuilds(oSites, FUNDS_14K, {}, &wOff);
                        const auto msOff = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - to1).count();
                        const bool ordersEq = oOn.orders.size() == oOff.orders.size() &&
                            std::ranges::equal(oOn.orders, oOff.orders, [](const auto & a, const auto & b) {
                                return a.tile == b.tile && a.unitId == b.unitId;
                            });
                        const std::string oMsg = std::string("v5.14(5I-a) Law 20a ") + tag +
                            ": 1H+3F multi-template residual-screen bound-on == unpruned bound-off [msOn=" +
                            std::to_string(msOn) + " msOff=" + std::to_string(msOff) +
                            " on=" + std::to_string(oOn.totalValue) + " off=" + std::to_string(oOff.totalValue) +
                            " exhOn=" + std::to_string(oOn.budgetExhausted) + " exhOff=" + std::to_string(oOff.budgetExhausted) + "]";
                        expect(!oOn.budgetExhausted && !oOff.budgetExhausted && msOff < MAX_MS_ORACLE &&
                               oOn.totalValue == oOff.totalValue && oOn.totalValue > 0 && ordersEq,
                               oMsg.c_str());
                    };
                    runOracleCase(true, OHORIZON - 1, "(2-beach H=5)");
                    runOracleCase(false, OHORIZON, "(1-beach H=6)");
                }
                const auto makeBeadScaleInput = [&](MilliFunds funds) {
                    ProductionModelInput inp;
                    inp.width = W; inp.height = H; inp.horizonTurns = HORIZON_20;
                    inp.currentFunds = funds; inp.nextTurnIncome = FUNDS_8K;
                    inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                    // Home island (x<=2, y>=12) + 5 target islands separated by sea; beaches at island edges.
                    const auto isLand = [](int x, int y) {
                        if (x <= 2 && y >= 12) return true;
                        if (x >= 5 && x <= 7 && y >= 10 && y <= 12) return true;
                        if (x >= 10 && x <= 12 && y >= 10 && y <= 12) return true;
                        if (x >= 5 && x <= 7 && y >= 4 && y <= 6) return true;
                        if (x >= 10 && x <= 12 && y >= 4 && y <= 6) return true;
                        if (x >= 15 && x <= 17 && y >= 6 && y <= 8) return true;
                        return false;
                    };
                    const auto isBeach = [](int x, int y) {
                        return (x == 2 && y == 14) || (x == 2 && y == 12) || (x == 5 && y == 11) ||
                            (x == 10 && y == 11) || (x == 5 && y == 5) || (x == 10 && y == 5) || (x == 15 && y == 7);
                    };
                    inp.grids = {
                        makeGrid(W, H, [&](int x, int y) { return isLand(x, y) ? 1 : IMPASSABLE_COST; }),
                        makeGrid(W, H, [&](int x, int y) { return (!isLand(x, y) || isBeach(x, y)) ? 1 : IMPASSABLE_COST; }),
                    };
                    ProductionUnitTemplate infT = makeAvTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF, 1, 1, -1, true, true, {55.0, 0.0});
                    infT.gridId = 0; infT.captureRate = CAP_FULL;
                    ProductionUnitTemplate boatT = makeAvTmpl(QStringLiteral("BLACK_BOAT"), COST_BOAT, MP_BOAT, 0, 0, -1, false, false, {0.0, 0.0});
                    boatT.gridId = 1; boatT.isTransporter = true; boatT.loadingPlace = 2;
                    boatT.unitType = static_cast<std::int32_t>(GameEnums::UnitType_Naval);
                    boatT.transportableTemplateIndices = {0}; boatT.hasExplicitTransportList = true;
                    boatT.refreshesTransportPassengersAtDawn = false;
                    boatT.maxFuel = BOAT_FUEL; boatT.dailyFuelBurn = 1;
                    std::vector<std::uint8_t> dockMask(static_cast<std::size_t>(W * H), 0);
                    for (int y = 0; y < H; ++y)
                        for (int x = 0; x < W; ++x)
                            if (isBeach(x, y))
                                dockMask[static_cast<std::size_t>(y * W + x)] = 1;
                    boatT.canLoadAtCell = dockMask; boatT.canUnloadAtCell = dockMask;
                    inp.templates = {infT, boatT};
                    inp.sites = {
                        {.tile = {2, 14}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("HARBOUR"), .buildableTemplateIndices = {1}},
                        {.tile = {0, 13}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}},
                        {.tile = {2, 15}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}},
                    };
                    // 30 neutral cities distributed across the 5 target islands.
                    const std::array<std::pair<int, int>, 5> origins{{{5, 10}, {10, 10}, {5, 4}, {10, 4}, {15, 6}}};
                    for (const auto & [ox, oy] : origins)
                    {
                        for (int dy = 0; dy < 3; ++dy)
                        {
                            for (int dx = 0; dx < 2; ++dx)
                                inp.properties.push_back({.tile = {ox + dx + 1, oy + dy}, .income = INC_CITY, .owner = OwnerSign::Neutral});
                        }
                    }
                    return inp;
                };
                const std::array<TilePoint, 3> openSites{{{2, 14}, {0, 13}, {2, 15}}};
                const ProductionModelInput inp16 = makeBeadScaleInput(FUNDS_16K);
                const auto t0 = std::chrono::steady_clock::now();
                const ProductionPlan p16On = UnifiedProductionModel(inp16).planBuilds(openSites, FUNDS_16K);
                const auto ms16 = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                const ProductionModelInput inp8 = makeBeadScaleInput(FUNDS_8K);
                const auto t1 = std::chrono::steady_clock::now();
                const ProductionPlan p8On = UnifiedProductionModel(inp8).planBuilds(openSites, FUNDS_8K);
                const auto ms8 = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t1).count();
                int boat16 = 0, inf16 = 0;
                for (const auto & o : p16On.orders)
                {
                    if (o.unitId == QStringLiteral("BLACK_BOAT")) ++boat16;
                    if (o.unitId == QStringLiteral("INFANTRY")) ++inf16;
                }
                const std::string l20Msg = "v5.14(5I-a) Law 20b: 1H+2F+30-prop island planBuilds <1s untruncated [ms16=" +
                    std::to_string(ms16) + " ms8=" + std::to_string(ms8) +
                    " on16=" + std::to_string(p16On.totalValue) + " on8=" + std::to_string(p8On.totalValue) +
                    " exh16=" + std::to_string(p16On.budgetExhausted) + " exh8=" + std::to_string(p8On.budgetExhausted) +
                    " boat=" + std::to_string(boat16) + " inf=" + std::to_string(inf16) + "]";
                expect(!p16On.budgetExhausted && !p8On.budgetExhausted &&
                       ms16 < MAX_MS_20 && ms8 < MAX_MS_20 &&
                       p16On.totalValue > 0 && p16On.totalValue >= p8On.totalValue && !p16On.orders.empty(),
                       l20Msg.c_str());
            }

            // Law 21 (#1396/#1501): (a) StrategicTravelFields + trValCache distant-unit >80% work savings with 100% exact score parity;
            // (b) 16-unit coupled_component_escape scaling <2s lossless without arbitrary K caps.
            {
                // Law 21a: 4 West cappers + 1 West enemy capper + 2 loaded Black Boats + 11 neutral cities + 1 distant East tank.
                static constexpr int W21 = 28, H21 = 12, DIST_MOVES = 10;
                static constexpr qint32 ID_BASE_21A = 8600;
                static constexpr std::int64_t WORK_21 = 50'000'000;
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W21; loc->height = H21;
                const auto isLand21 = [](int x, int) { return x <= 11 || (x >= 14 && x <= 19) || x >= 23; };
                const auto isBeach21 = [](int x, int y) { return (x == 11 || x == 14) && (y == 2 || y == 5 || y == 8); };
                loc->grids = {
                    makeGrid(W21, H21, [&](int x, int y) { return isLand21(x, y) ? 1 : IMPASSABLE_COST; }),
                    makeGrid(W21, H21, [&](int x, int y) { return (!isLand21(x, y) || isBeach21(x, y)) ? 1 : IMPASSABLE_COST; }),
                };
                std::vector<CombatPawn> units21;
                std::vector<KnownUnit> kUnits21;
                std::vector<KnownUnitLink> links21;
                std::vector<AssignmentActor> actors21;
                std::vector<std::int32_t> stockRows21;
                const std::array<TilePoint, 4> capPos21{{{2, 2}, {2, 5}, {2, 8}, {5, 5}}};
                for (int i = 0; i < 4; ++i)
                {
                    const qint32 eid = ID_BASE_21A + i;
                    CombatPawn p = makePawn(eid, capPos21[static_cast<std::size_t>(i)], MP_INF, COST_INF, false, false, 0, 0);
                    p.capper = true;
                    units21.push_back(p);
                    KnownUnit k = makeKnown(capPos21[static_cast<std::size_t>(i)], 0, MP_INF, 1, 1, true, true, false);
                    k.canCapture = true; k.captureRate = CAP_FULL;
                    kUnits21.push_back(k);
                    links21.push_back({eid, capPos21[static_cast<std::size_t>(i)]});
                    actors21.push_back({i, eid, {makePosCand(i, capPos21[static_cast<std::size_t>(i)], capPos21[static_cast<std::size_t>(i)], COST_INF)}});
                    stockRows21.push_back(NO_STOCK_ROW);
                }
                for (int b = 0; b < 2; ++b)
                {
                    const int boatKi = static_cast<int>(units21.size());
                    const int cargoKi = boatKi + 1;
                    const qint32 bEid = ID_BASE_21A + 10 + b * 2;
                    const qint32 cEid = ID_BASE_21A + 11 + b * 2;
                    const TilePoint bp{11, b == 0 ? 2 : 8};
                    CombatPawn pb = makePawn(bEid, bp, MP_BOAT, COST_BOAT, false, false, 1, 1);
                    pb.hasNativeWeapon = false; pb.transportCapacity = true; pb.loadingPlace = 2;
                    pb.loadedUnitCount = 1; pb.loadedCargoKis = {cargoKi}; pb.loadedCargoCost = COST_INF;
                    units21.push_back(pb);
                    kUnits21.push_back(makeKnown(bp, 0, MP_BOAT, 0, 0, false, false, false));
                    links21.push_back({bEid, bp});
                    actors21.push_back({boatKi, bEid, {makePosCand(boatKi, bp, bp, COST_BOAT)}});
                    stockRows21.push_back(NO_STOCK_ROW);
                    CombatPawn pc = makePawn(cEid, bp, MP_INF, COST_INF, false, false, 0, 0);
                    pc.present = false; pc.capper = true; pc.carrierKnowledgeIndex = boatKi; pc.cargoSlotIndex = 0;
                    units21.push_back(pc);
                    KnownUnit kc = makeKnown(bp, 0, MP_INF, 1, 1, true, true, false);
                    kc.canCapture = true; kc.captureRate = CAP_FULL; kc.carrier = boatKi;
                    kUnits21.push_back(kc);
                    links21.push_back({NO_UNIT, INVALID_TILE});
                }
                const int tankKi = static_cast<int>(units21.size());
                const qint32 tEid = ID_BASE_21A + 30;
                units21.push_back(makePawn(tEid, {25, 5}, MP_TANK, COST_TANK, false, false, 0, 0));
                kUnits21.push_back(makeKnown({25, 5}, 0, MP_TANK, 1, 1, true, true, false));
                links21.push_back({tEid, {25, 5}});
                std::vector<CandidateBundle> tankCands;
                tankCands.push_back(makePosCand(tankKi, {25, 5}, {25, 5}, COST_TANK));
                for (int dx = 0; dx < 5; ++dx)
                {
                    for (int dy = 0; dy < 2; ++dy)
                    {
                        const TilePoint dst{23 + dx, 4 + dy};
                        if (dst != TilePoint{25, 5})
                            tankCands.push_back(makePosCand(tankKi, {25, 5}, dst, COST_TANK));
                    }
                }
                actors21.push_back({tankKi, tEid, std::move(tankCands)});
                stockRows21.push_back(NO_STOCK_ROW);
                const qint32 eEid = ID_BASE_21A + 40;
                CombatPawn pEnemy = makePawn(eEid, {8, 5}, MP_INF, COST_INF, true, false, 0, 0);
                pEnemy.capper = true;
                units21.push_back(pEnemy);
                KnownUnit kEnemy = makeKnown({8, 5}, 1, MP_INF, 1, 1, true, true, false);
                kEnemy.canCapture = true; kEnemy.captureRate = CAP_FULL;
                kUnits21.push_back(kEnemy);
                links21.push_back({eEid, {8, 5}});
                loc->units = std::move(units21);
                loc->weapon = [](int, int, int) { return 0.0; };
                const auto know = BattlefieldKnowledge::forTest(W21, H21, kUnits21);
                std::vector<PropertyFacts> props;
                props.push_back(makeProp(9, 0, NO_OWNER, false));
                props.push_back(makeProp(9, 4, NO_OWNER, true));
                props.push_back(makeProp(9, 8, 1, false, ObjectiveKind::Headquarters));
                props.push_back(makeProp(9, 11, NO_OWNER, false));
                for (const int y : {1, 4, 7, 10}) props.push_back(makeProp(16, y, NO_OWNER, false));
                for (const int y : {2, 6, 9}) props.push_back(makeProp(18, y, NO_OWNER, false));
                const auto built = buildProb(8610, links21, std::move(actors21), stockRows21);
                std::int64_t workWarm = WORK_21;
                loc->workLeft = &workWarm;
                const ReplyBoard board = mkBoard(W21, H21, loc);
                UnifiedTeamEvaluator evWarm(*built.problem, know, makeEmptyField(W21), props, *loc, board, 1, workWarm, neutralHqFn(), zeroSlotsFn());
                std::int64_t coldFirstWork = 0;
                std::int64_t warmLaterWork = 0;
                bool allExact = true;
                for (int ci = 0; ci < DIST_MOVES; ++ci)
                {
                    std::vector<int> team(built.problem->actors().size(), 0);
                    team.back() = ci;
                    const std::int64_t wBefore = workWarm;
                    const UnifiedTeamScore scWarm = evWarm.evaluate(team);
                    const std::int64_t spent = wBefore - workWarm;
                    if (ci == 0)
                        coldFirstWork = spent;
                    else
                        warmLaterWork += spent;
                    std::int64_t wCold = WORK_21;
                    loc->workLeft = &wCold;
                    UnifiedTeamEvaluator evCold(*built.problem, know, makeEmptyField(W21), props, *loc, board, 1, wCold, neutralHqFn(), zeroSlotsFn());
                    const UnifiedTeamScore scCold = evCold.evaluate(team);
                    loc->workLeft = &workWarm;
                    if (!scWarm.valid || !scCold.valid ||
                        scWarm.rankingKey() != scCold.rankingKey() ||
                        scWarm.worstEconomicValue != scCold.worstEconomicValue)
                    {
                        allExact = false;
                    }
                }
                const std::uint64_t stHits = evWarm.strategicTravelCacheHits();
                const std::uint64_t stTotal = stHits + evWarm.strategicTravelCacheMisses();
                const std::uint64_t trHits = evWarm.transportValCacheHits();
                const std::uint64_t trTotal = trHits + evWarm.transportValCacheMisses();
                const std::string l21aMsg = "v5.14(5I-b) Law 21a: distant-unit StrategicTravelFields + trValCache >80% hit rate & exact score parity [st=" +
                    std::to_string(stHits) + "/" + std::to_string(stTotal) +
                    " tr=" + std::to_string(trHits) + "/" + std::to_string(trTotal) +
                    " coldWork=" + std::to_string(coldFirstWork) +
                    " avgWarmWork=" + std::to_string(warmLaterWork / std::max(1, DIST_MOVES - 1)) +
                    " exact=" + std::to_string(allExact) + "]";
                expect(allExact && stTotal > 0 && trTotal > 0 &&
                       stHits * 5 > stTotal * 4 && trHits * 5 > trTotal * 4,
                       l21aMsg.c_str());

                // Law 21b: 16-unit board with 1 localized 3-unit coupled cluster + 13 independent units scales <2s and matches dirty-off.
                static constexpr int W21B = 24, H21B = 12, N_ACTORS_21B = 16, MAX_MS_21B = 2000;
                static constexpr qint32 ID_BASE_21B = 8700;
                auto locB = std::make_shared<CombatTerrain>();
                locB->width = W21B; locB->height = H21B;
                locB->grids = {makeGrid(W21B, H21B, [](int, int) { return 1; })};
                std::vector<KnownUnit> kUnitsB;
                std::vector<KnownUnitLink> initPosB;
                std::vector<AssignmentActor> actorSpecsB;
                std::vector<std::int32_t> stockRowsB;
                for (int i = 0; i < N_ACTORS_21B; ++i)
                {
                    const int col = (i < 3) ? (1 + i) : (1 + ((i - 3) % 4) * 5);
                    const int row = (i < 3) ? 1 : (4 + ((i - 3) / 4) * 2);
                    const TilePoint orig{col, row};
                    const qint32 eid = ID_BASE_21B + i;
                    CombatPawn p = makePawn(eid, orig, MP_TANK, COST_TANK, false, false, 0, 0);
                    locB->units.push_back(p);
                    kUnitsB.push_back(makeKnown(orig, 0, MP_TANK, 1, 1, true, true, false));
                    initPosB.push_back({eid, orig});
                    std::vector<CandidateBundle> cands{
                        makePosCand(i, orig, orig, COST_TANK),
                        makePosCand(i, orig, {orig.x + 1, orig.y}, COST_TANK),
                        makePosCand(i, orig, {orig.x, orig.y + 1}, COST_TANK),
                    };
                    actorSpecsB.push_back({i, eid, std::move(cands)});
                    stockRowsB.push_back(NO_STOCK_ROW);
                }
                const qint32 eidEnemyB = ID_BASE_21B + N_ACTORS_21B;
                const TilePoint enemyTileB{4, 1};
                locB->units.push_back(makePawn(eidEnemyB, enemyTileB, MP_TANK, COST_TANK, true, false, 0, 0));
                kUnitsB.push_back(makeKnown(enemyTileB, 1, MP_TANK, 1, 1, true, true, false));
                initPosB.push_back({eidEnemyB, enemyTileB});
                locB->weapon = [&](int a, int b, int dist) {
                    return (dist == 1 && a != b && a >= 0 && b >= 0 &&
                            a < static_cast<int>(locB->units.size()) && b < static_cast<int>(locB->units.size()) &&
                            locB->units[static_cast<std::size_t>(a)].enemy != locB->units[static_cast<std::size_t>(b)].enemy)
                        ? 55.0 : 0.0;
                };
                locB->ownFire = [&](int a, TilePoint, int b, double, double, std::array<int, 2>) -> OwnFireReport {
                    if (a >= 0 && a < 3 && b == N_ACTORS_21B)
                        return {.damage = 55.0, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                    return {};
                };
                CandidateBundle fire0 = makePosCand(0, {1, 1}, {3, 1}, COST_TANK);
                fire0.bundle.components.push_back(fireComponent(FireFacts{
                    .targetUnitId = N_ACTORS_21B, .targetTile = enemyTileB, .targetReplacementCost = COST_TANK,
                    .targetHpSteps = UNIT_HP_STEPS, .damageSteps = 5, .counterSteps = 0,
                    .targetRealHp = static_cast<double>(UNIT_HP_STEPS),
                    .isolated = {.damage = 55.0, .counter = 0.0, .weapon = 0, .counterWeapon = -1}}));
                actorSpecsB[0].candidates.push_back(std::move(fire0));
                const auto knowB = BattlefieldKnowledge::forTest(W21B, H21B, kUnitsB);
                const auto builtB = buildProb(8620, initPosB, actorSpecsB, stockRowsB);
                const std::vector<int> startB(N_ACTORS_21B, 0);
                std::int64_t workBOn = WORK_21, workBOff = WORK_21;
                locB->workLeft = &workBOn;
                const ReplyBoard boardB = mkBoard(W21B, H21B, locB);
                const auto tb0 = std::chrono::steady_clock::now();
                const auto resBOn = optimizeUnifiedTeam(*builtB.problem, knowB, makeEmptyField(W21B), {}, *locB,
                    boardB, startB, startB, 1, workBOn, neutralHqFn(), zeroSlotsFn(), nullptr, nullptr, {}, false);
                const auto msBOn = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - tb0).count();
                locB->workLeft = &workBOff;
                const auto resBOff = optimizeUnifiedTeam(*builtB.problem, knowB, makeEmptyField(W21B), {}, *locB,
                    boardB, startB, startB, 1, workBOff, neutralHqFn(), zeroSlotsFn(), nullptr, nullptr, {}, true);
                const std::string l21bMsg = "v5.14(5I-b) Law 21b: 16-unit coupled_component_escape <2s lossless dirty-on == dirty-off [ms=" +
                    std::to_string(msBOn) + " evalsOn=" + std::to_string(resBOn.evals) +
                    " evalsOff=" + std::to_string(resBOff.evals) + "]";
                expect(resBOn.bestScore.valid && resBOff.bestScore.valid && msBOn < MAX_MS_21B &&
                       resBOn.bestScore.rankingKey() == resBOff.bestScore.rankingKey() &&
                       resBOn.bestTeam == resBOff.bestTeam,
                       l21bMsg.c_str());

                // Law 21b-path: 3-unit path component (0 - 1 - 2, deg(0)=1, no 0-2 edge) must be visited by Wernicke ESU.
                static constexpr int W21P = 10, H21P = 6;
                static constexpr qint32 ID_BASE_21P = 8800;
                auto locP = std::make_shared<CombatTerrain>();
                locP->width = W21P; locP->height = H21P;
                locP->grids = {makeGrid(W21P, H21P, [](int, int) { return 1; })};
                const TilePoint p0{1, 2}, p1{4, 1}, p2{3, 2}, p2Alt{4, 2}, pEnemyTile{2, 2};
                locP->units = {
                    makePawn(ID_BASE_21P + 0, p0, MP_TANK, COST_TANK, false, false, 0, 0),
                    makePawn(ID_BASE_21P + 1, p1, MP_TANK, COST_TANK, false, false, 0, 0),
                    makePawn(ID_BASE_21P + 2, p2, MP_TANK, COST_INF, false, false, 0, 0),
                    makePawn(ID_BASE_21P + 3, pEnemyTile, MP_TANK, COST_TANK, true, false, 0, 0),
                };
                std::vector<KnownUnit> kUnitsP{
                    makeKnown(p0, 0, MP_TANK, 1, 1, true, true, false),
                    makeKnown(p1, 0, MP_TANK, 1, 1, true, true, false),
                    makeKnown(p2, 0, MP_TANK, 0, 0, false, false, false),
                    makeKnown(pEnemyTile, 1, MP_TANK, 1, 1, true, true, false),
                };
                std::vector<KnownUnitLink> initPosP{
                    {ID_BASE_21P + 0, p0}, {ID_BASE_21P + 1, p1}, {ID_BASE_21P + 2, p2}, {ID_BASE_21P + 3, pEnemyTile},
                };
                static constexpr double ENEMY_BASE_21P = 140.0;
                static constexpr double ENEMY_POST_HIT_CTR_21P = 63.0;
                locP->weapon = [&](int a, int b, int dist) {
                    if (dist != 1 || a < 0 || b < 0 || a == b || a >= 4 || b >= 4)
                        return 0.0;
                    if (locP->units[static_cast<std::size_t>(a)].enemy == locP->units[static_cast<std::size_t>(b)].enemy)
                        return 0.0;
                    if (a == 2 || b == 2)
                        return 0.0;
                    return (a == 3) ? ENEMY_BASE_21P : 55.0;
                };
                locP->ownFire = [&](int a, TilePoint, int b, double aHp, double dHp, std::array<int, 2>) -> OwnFireReport {
                    if ((a == 0 || a == 1) && b == 3)
                    {
                        const double dmg = 55.0 * (aHp / 10.0);
                        const double rem = dHp - dmg / 10.0;
                        const double ctr = rem > 0.0 ? ENEMY_BASE_21P * (rem / 10.0) : 0.0;
                        return {.damage = dmg, .counter = ctr, .weapon = 0, .counterWeapon = rem > 0.0 ? 0 : -1};
                    }
                    return {};
                };
                CandidateBundle fP0 = makePosCand(0, p0, p0, COST_TANK);
                fP0.bundle.components.push_back(fireComponent(FireFacts{
                    .targetUnitId = 3, .targetTile = pEnemyTile, .targetReplacementCost = COST_TANK,
                    .targetHpSteps = UNIT_HP_STEPS, .damageSteps = 5, .counterSteps = 6,
                    .targetRealHp = static_cast<double>(UNIT_HP_STEPS),
                    .isolated = {.damage = 55.0, .counter = ENEMY_POST_HIT_CTR_21P, .weapon = 0, .counterWeapon = 0}}));
                CandidateBundle fP1 = makePosCand(1, p1, p2, COST_TANK);
                fP1.bundle.components.push_back(fireComponent(FireFacts{
                    .targetUnitId = 3, .targetTile = pEnemyTile, .targetReplacementCost = COST_TANK,
                    .targetHpSteps = UNIT_HP_STEPS, .damageSteps = 5, .counterSteps = 6,
                    .targetRealHp = static_cast<double>(UNIT_HP_STEPS),
                    .isolated = {.damage = 55.0, .counter = ENEMY_POST_HIT_CTR_21P, .weapon = 0, .counterWeapon = 0}}));
                std::vector<AssignmentActor> actorSpecsP{
                    {0, ID_BASE_21P + 0, {makePosCand(0, p0, p0, COST_TANK), std::move(fP0)}},
                    {1, ID_BASE_21P + 1, {makePosCand(1, p1, p1, COST_TANK), std::move(fP1)}},
                    {2, ID_BASE_21P + 2, {makePosCand(2, p2, p2, COST_INF), makePosCand(2, p2, p2Alt, COST_INF)}},
                };
                const auto knowP = BattlefieldKnowledge::forTest(W21P, H21P, kUnitsP);
                const auto builtP = buildProb(8625, initPosP, actorSpecsP, {NO_STOCK_ROW, NO_STOCK_ROW, NO_STOCK_ROW});
                const std::vector<int> startP{0, 0, 0};
                std::int64_t workP = WORK_21;
                locP->workLeft = &workP;
                const ReplyBoard boardP = mkBoard(W21P, H21P, locP);
                const auto resP = optimizeUnifiedTeam(*builtP.problem, knowP, makeEmptyField(W21P), {}, *locP,
                    boardP, startP, startP, 1, workP, neutralHqFn(), zeroSlotsFn(), nullptr, nullptr, {}, false);
                const std::vector<int> expectedPathTeam{1, 1, 1};
                const std::string l21pMsg = "v5.14(5I-b) Law 21b-path: Wernicke ESU visits 3-unit path (0-1-2, deg(0)=1) and finds lethal combo [team=" +
                    std::to_string(resP.bestTeam.size() > 0 ? resP.bestTeam[0] : -1) + "," +
                    std::to_string(resP.bestTeam.size() > 1 ? resP.bestTeam[1] : -1) + "," +
                    std::to_string(resP.bestTeam.size() > 2 ? resP.bestTeam[2] : -1) + "]";
                expect(resP.bestScore.valid && resP.bestTeam == expectedPathTeam, l21pMsg.c_str());
            }

            // Law 22 (Commit 5J): 3P FFA enemyMarginalOpenSitesValue partitions by ownerId (no treasury/ferry pooling across rivals).
            {
                static constexpr int W22 = 8, H22 = 4, H_TURNS_22 = 14;
                static constexpr MilliFunds FUNDS_P1_22 = 8'000'000, FUNDS_P2_22 = 2'000'000, FUNDS_BOTH_22 = 10'000'000;
                static constexpr MilliFunds INC_1K_22 = 1'000'000;
                static constexpr std::int32_t BOAT_FUEL_22 = 60;
                const auto makeFfaInput = [&](bool sameOwner) {
                    ProductionModelInput inp;
                    inp.width = W22; inp.height = H22; inp.horizonTurns = H_TURNS_22;
                    inp.currentFunds = INC_1K_22; inp.nextTurnIncome = INC_1K_22;
                    inp.planWorkBudget = TEST_WORK;
                    inp.computeEnemySiteSurpluses = true;
                    const auto isLand = [](int x, int) { return x <= 2 || x >= 5; };
                    const auto isBeach = [](int x, int y) { return (x == 2 || x == 5) && y == 1; };
                    inp.grids = {
                        makeGrid(W22, H22, [&](int x, int y) { return isLand(x, y) ? 1 : IMPASSABLE_COST; }),
                        makeGrid(W22, H22, [&](int x, int y) { return (!isLand(x, y) || isBeach(x, y)) ? 1 : IMPASSABLE_COST; }),
                    };
                    ProductionUnitTemplate infT = makeAvTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF, 1, 1, -1, true, true, {55.0, 0.0});
                    infT.gridId = 0; infT.captureRate = CAP_FULL;
                    ProductionUnitTemplate boatT = makeAvTmpl(QStringLiteral("BLACK_BOAT"), COST_BOAT, MP_BOAT, 0, 0, -1, false, false, {0.0, 0.0});
                    boatT.gridId = 1; boatT.isTransporter = true; boatT.loadingPlace = 2;
                    boatT.unitType = static_cast<std::int32_t>(GameEnums::UnitType_Naval);
                    boatT.transportableTemplateIndices = {0}; boatT.hasExplicitTransportList = true;
                    boatT.refreshesTransportPassengersAtDawn = false;
                    boatT.maxFuel = BOAT_FUEL_22; boatT.dailyFuelBurn = 1;
                    std::vector<std::uint8_t> dockMask(static_cast<std::size_t>(W22 * H22), 0);
                    dockMask[static_cast<std::size_t>(1 * W22 + 2)] = 1;
                    dockMask[static_cast<std::size_t>(1 * W22 + 5)] = 1;
                    boatT.canLoadAtCell = dockMask; boatT.canUnloadAtCell = dockMask;
                    inp.templates = {infT, boatT};
                    const ProductionDawnFinance finP1{sameOwner ? FUNDS_BOTH_22 : FUNDS_P1_22, INC_1K_22, 0, 0, 1};
                    const ProductionDawnFinance finP2{sameOwner ? FUNDS_BOTH_22 : FUNDS_P2_22, INC_1K_22, 0, 0, sameOwner ? 1 : 2};
                    inp.sites = {
                        {.tile = {2, 1}, .owner = OwnerSign::Enemy, .buildingId = QStringLiteral("HARBOUR"),
                         .buildableTemplateIndices = {1}, .ownerAvailableFunds = finP1.openingFunds,
                         .ownerLiquidFunds = finP1.openingFunds, .ownerIncome = INC_1K_22, .ownerDawnFinance = finP1},
                        {.tile = {0, 1}, .owner = OwnerSign::Enemy, .buildingId = QStringLiteral("FACTORY"),
                         .buildableTemplateIndices = {0}, .ownerAvailableFunds = finP2.openingFunds,
                         .ownerLiquidFunds = finP2.openingFunds, .ownerIncome = INC_1K_22, .ownerDawnFinance = finP2},
                    };
                    for (int x = 6; x <= 7; ++x)
                        for (int y = 0; y < 3; ++y)
                            inp.properties.push_back({.tile = {x, y}, .income = INC_1K_22, .owner = OwnerSign::Neutral});
                    return inp;
                };
                const std::array<TilePoint, 2> bothEnemySites{{{2, 1}, {0, 1}}};
                const std::array<TilePoint, 1> harborOnly{{{2, 1}}};
                const std::array<TilePoint, 1> factoryOnly{{{0, 1}}};
                const UnifiedProductionModel ffaMdl(makeFfaInput(false));
                const UnifiedProductionModel sameMdl(makeFfaInput(true));
                const MilliFunds vFfaBoth = ffaMdl.enemyMarginalOpenSitesValue(bothEnemySites, FUNDS_BOTH_22);
                const MilliFunds vFfaWorker = ffaMdl.cloneForParallelWorker(true).enemyMarginalOpenSitesValue(bothEnemySites, FUNDS_BOTH_22);
                const MilliFunds vFfaH = ffaMdl.enemyMarginalOpenSitesValue(harborOnly, FUNDS_P1_22);
                const MilliFunds vFfaF = ffaMdl.enemyMarginalOpenSitesValue(factoryOnly, FUNDS_P2_22);
                const MilliFunds vSameBoth = sameMdl.enemyMarginalOpenSitesValue(bothEnemySites, FUNDS_BOTH_22);
                const std::string l22Msg = "v5.14(5J) Law 22: 3P FFA enemyMarginalOpenSitesValue isolates per-owner treasuries and ferries [ffaBoth=" +
                    std::to_string(vFfaBoth) + " ffaWorker=" + std::to_string(vFfaWorker) +
                    " ffaH=" + std::to_string(vFfaH) + " ffaF=" + std::to_string(vFfaF) +
                    " sameBoth=" + std::to_string(vSameBoth) + "]";
                expect(vFfaBoth == 0 && vFfaH == 0 && vFfaF == 0 && vFfaWorker == vFfaBoth && vSameBoth > 0, l22Msg.c_str());
            }

            // Law 23 (Commit 5K-a): Capture-turn-delay denial conservation & non-positive enemy-reply counter-fire denial.
            {
                static constexpr int W23 = 7, H23 = 3, H_TURNS_23 = 10;
                static constexpr double DMG_CHIP_23 = 15.0, DMG_HALF_23 = 50.0, DMG_KILL_23 = 100.0;
                static constexpr double DMG_SHOT_23 = 35.0, DMG_CTR_23 = 25.0, DMG_REPLY_23 = 90.0;
                static constexpr MilliFunds STAKE_10K_23 = 10'000'000;
                static constexpr MilliFunds CHIP_CEIL_23 = 250'000, HALF_FLOOR_23 = 1'500'000, KILL_FLOOR_23 = 8'000'000;
                static constexpr MilliFunds HALF_KILL_DIV_23 = 3;
                const auto evalLaw23 = [&](double dealPct, double eStrikePct, double ctrPct,
                                           bool repOnTile, bool disableBounds) {
                    ProductionModelInput inp;
                    inp.width = W23; inp.height = H23; inp.horizonTurns = H_TURNS_23;
                    inp.currentFunds = COST_INF; inp.planWorkBudget = TEST_WORK; inp.disableSearchBounds = disableBounds;
                    inp.grids.push_back(makeGrid(W23, H23, [](int, int) { return 1; }));
                    ProductionUnitTemplate t = makeAvTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF, 1, 1, 1, true, false, {dealPct});
                    t.baseDamageVsEnemy = {dealPct}; t.returnDamageFromEnemy = {0.0};
                    t.enemyFirstStrikeVsMe = {eStrikePct}; t.counterDamageWhenStruck = {ctrPct};
                    inp.templates = {t};
                    inp.sites = {{.tile = {0, 1}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}}};
                    inp.ownProperties = {{.tile = {3, 1}, .captureLoss = STAKE_10K_23, .income = INC_CITY}};
                    inp.enemies = {{.tile = {2, 1}, .gridId = 0, .replacementCost = COST_INF, .hp = UNIFIED_PROD_FULL_HP, .movementPoints = MP_INF,
                                    .canMoveAndFire = true, .canCapture = true, .captureRate = CAP_FULL, .repairsOnTile = repOnTile}};
                    const std::array<TilePoint, 1> openSites{TilePoint{0, 1}};
                    const ProductionPlan plan = UnifiedProductionModel(inp).planBuilds(openSites, COST_INF);
                    return plan.orders.empty() ? MilliFunds{0} : plan.orders.front().combatGain;
                };
                const MilliFunds chipGain = evalLaw23(DMG_CHIP_23, 0.0, 0.0, true, false);
                const MilliFunds halfGain = evalLaw23(DMG_HALF_23, 0.0, 0.0, false, false);
                const MilliFunds halfOffGain = evalLaw23(DMG_HALF_23, 0.0, 0.0, false, true);
                const MilliFunds killGain = evalLaw23(DMG_KILL_23, 0.0, 0.0, true, false);
                const MilliFunds noReplyGain = evalLaw23(DMG_SHOT_23, 0.0, DMG_CTR_23, false, false);
                const MilliFunds replyGain = evalLaw23(DMG_SHOT_23, DMG_REPLY_23, DMG_CTR_23, false, false);
                const std::string l23Msg = "v5.14(5K-a) Law 23: exact capture-delay denial & non-positive enemy-reply denial [chip=" +
                    std::to_string(chipGain) + " half=" + std::to_string(halfGain) + " halfOff=" + std::to_string(halfOffGain) +
                    " kill=" + std::to_string(killGain) + " noReply=" + std::to_string(noReplyGain) +
                    " reply=" + std::to_string(replyGain) + "]";
                expect(chipGain <= CHIP_CEIL_23 && halfGain > HALF_FLOOR_23 && halfGain * HALF_KILL_DIV_23 < killGain &&
                           halfGain == halfOffGain && killGain > KILL_FLOOR_23 && killGain > halfGain &&
                           replyGain <= noReplyGain,
                       l23Msg.c_str());
            }

            // Law 24 (Commit 5K-b): Multi-turn, multi-defender, and spawn-aware strategic capture gate with 1:1 mirror.
            {
                static constexpr int HQ_FAR_24 = 5, HQ_NEAR_24 = 3, DEF_FAR_X_24 = 13, DEF_NEAR_X_24 = 4;
                static constexpr double DMG_KILL_24 = 100.0, DMG_PAIR_24 = 60.0;
                const MilliFunds noDefBonus = evalLaw24Scenario(false, HQ_FAR_24, {}, false, 0);
                const MilliFunds multiTurnBonus = evalLaw24Scenario(false, HQ_FAR_24, {{{DEF_FAR_X_24, 1}, MP_TANK, DMG_KILL_24}}, false, 0);
                const MilliFunds twoDefBonus = evalLaw24Scenario(
                    false, HQ_NEAR_24, {{{DEF_NEAR_X_24, 1}, MP_INF, DMG_PAIR_24}, {{HQ_NEAR_24, 2}, MP_INF, DMG_PAIR_24}}, false, 0);
                const MilliFunds brokeOwnBonus = evalLaw24Scenario(false, HQ_NEAR_24, {}, true, 0);
                const MilliFunds spawnOwnBonus = evalLaw24Scenario(false, HQ_NEAR_24, {}, true, COST_TANK);
                const MilliFunds brokeMirrorRisk = evalLaw24Scenario(true, HQ_NEAR_24, {}, true, 0);
                const MilliFunds spawnMirrorRisk = evalLaw24Scenario(true, HQ_NEAR_24, {}, true, COST_TANK);
                const MilliFunds activeBrokeRisk = evalLaw24Scenario(true, HQ_NEAR_24, {}, true, 0, true, CAP_HALF);
                const MilliFunds activeSpawnRisk = evalLaw24Scenario(true, HQ_NEAR_24, {}, true, COST_TANK, true, CAP_HALF);
                const MilliFunds occOwnFacRisk = evalLaw24Scenario(
                    true, HQ_NEAR_24, {{{HQ_NEAR_24 + 2, 1}, MP_INF, 0.0}}, true, COST_TANK);
                static constexpr MilliFunds HQ_FLOOR_24 = 5'000'000, BLOCKED_CEIL_24 = 250'000;
                const std::string l24Msg = "v5.14(5K-b) Law 24: multi-turn, multi-defender & spawn-aware strategic gate + 1:1 mirror [noDef=" +
                    std::to_string(noDefBonus) + " multiTurn=" + std::to_string(multiTurnBonus) +
                    " twoDef=" + std::to_string(twoDefBonus) + " brokeOwn=" + std::to_string(brokeOwnBonus) +
                    " spawnOwn=" + std::to_string(spawnOwnBonus) + " brokeMir=" + std::to_string(brokeMirrorRisk) +
                    " spawnMir=" + std::to_string(spawnMirrorRisk) + " actBroke=" + std::to_string(activeBrokeRisk) +
                    " actSpawn=" + std::to_string(activeSpawnRisk) + " occFac=" + std::to_string(occOwnFacRisk) + "]";
                expect(noDefBonus >= HQ_FLOOR_24 && multiTurnBonus <= BLOCKED_CEIL_24 &&
                           twoDefBonus <= BLOCKED_CEIL_24 && brokeOwnBonus >= HQ_FLOOR_24 &&
                           spawnOwnBonus <= BLOCKED_CEIL_24 && spawnMirrorRisk == 0 &&
                           (brokeOwnBonus - spawnOwnBonus) == (brokeMirrorRisk - spawnMirrorRisk) &&
                           activeBrokeRisk >= HQ_FLOOR_24 && activeSpawnRisk == 0 && occOwnFacRisk >= HQ_FLOOR_24,
                       l24Msg.c_str());
            }

            // Law 25 (Commit 5K-c): Physical per-property escort replaces global hasDirectArmor cliff + cash monotonicity.
            {
                static constexpr int W25 = 12, H25 = 3, H_TURNS_25 = 10, CITY_X_25 = 3, ENEMY_X_25 = 4;
                static constexpr MilliFunds COST_RECON_25 = 4'000'000, FUNDS_1K_25 = 1'000'000;
                static constexpr MilliFunds FUNDS_4K_25 = 4'000'000, FUNDS_6K_25 = 6'000'000, FUNDS_8K_25 = 8'000'000;
                static constexpr MilliFunds INC_10K_25 = 10'000'000;
                static constexpr int MP_RECON_25 = 8;
                static constexpr double DMG_SCRATCH_25 = 5.0, DMG_KILL_25 = 85.0;
                const auto makeLaw25Inp = [&](double initEnemyCov) {
                    ProductionModelInput inp;
                    inp.width = W25; inp.height = H25; inp.horizonTurns = H_TURNS_25;
                    inp.currentFunds = FUNDS_6K_25; inp.nextTurnIncome = INC_10K_25; inp.planWorkBudget = TEST_WORK;
                    inp.grids.push_back(makeGrid(W25, H25, [](int, int) { return 1; }));
                    ProductionUnitTemplate infT = makeAvTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF, 1, 1, -1, true, true, {DMG_SCRATCH_25, DMG_SCRATCH_25});
                    infT.baseDamageVsEnemy = {DMG_SCRATCH_25}; infT.returnDamageFromEnemy = {DMG_KILL_25}; infT.enemyFirstStrikeVsMe = {DMG_KILL_25};
                    ProductionUnitTemplate recT = makeAvTmpl(QStringLiteral("RECON"), COST_RECON_25, MP_RECON_25, 1, 1, -1, true, false, {DMG_SCRATCH_25, DMG_SCRATCH_25});
                    recT.baseDamageVsEnemy = {DMG_SCRATCH_25}; recT.returnDamageFromEnemy = {DMG_KILL_25}; recT.enemyFirstStrikeVsMe = {DMG_KILL_25};
                    inp.templates = {infT, recT};
                    inp.sites = {{.tile = {0, 1}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1}}};
                    inp.properties = {{.tile = {CITY_X_25, 1}, .income = INC_CITY, .owner = OwnerSign::Neutral,
                                       .claimedTurn = H_TURNS_25, .enemyCapperTurn = 1}};
                    inp.enemies = {{.tile = {ENEMY_X_25, 1}, .gridId = 0, .replacementCost = COST_TANK, .hp = UNIFIED_PROD_FULL_HP,
                                    .movementPoints = MP_TANK, .canMoveAndFire = true, .initialFriendlyCoverage = initEnemyCov}};
                    return inp;
                };
                const std::array<TilePoint, 1> ownSite25{TilePoint{0, 1}};
                const UnifiedProductionModel uncovMdl(makeLaw25Inp(0.0));
                const UnifiedProductionModel covMdl(makeLaw25Inp(1.0));
                const ProductionPlan uncovPlan = uncovMdl.planBuilds(ownSite25, FUNDS_6K_25);
                const ProductionPlan covPlan = covMdl.planBuilds(ownSite25, FUNDS_6K_25);
                const bool builtRecon = std::ranges::any_of(uncovPlan.orders, [](const ProductionBuildOrder & o) { return o.templateIndex == 1; });
                const MilliFunds v1k = covMdl.planBuilds(ownSite25, FUNDS_1K_25).totalValue;
                const MilliFunds v4k = covMdl.planBuilds(ownSite25, FUNDS_4K_25).totalValue;
                const MilliFunds v8k = covMdl.planBuilds(ownSite25, FUNDS_8K_25).totalValue;
                const std::string l25Msg = "v5.14(5K-c) Law 25: physical per-property escort & cash monotonicity [builtRecon=" +
                    std::to_string(builtRecon) + " uncovTmrw=" + std::to_string(uncovPlan.tomorrowUtility) +
                    " uncovSave=" + std::to_string(uncovPlan.saveOnlyValue) + " uncovTot=" + std::to_string(uncovPlan.totalValue) +
                    " covTot=" + std::to_string(covPlan.totalValue) + " v1k=" + std::to_string(v1k) +
                    " v4k=" + std::to_string(v4k) + " v8k=" + std::to_string(v8k) + "]";
                expect(!builtRecon && uncovPlan.tomorrowUtility <= uncovPlan.saveOnlyValue &&
                           covPlan.totalValue > uncovPlan.totalValue && v8k >= v4k && v4k >= v1k,
                       l25Msg.c_str());
            }

            // Law 26 (Commit 5K-c): Dynamic horizon boundary (H=6, 10, 14) books 0 at ETA>=H and exact delay delta.
            {
                static constexpr int W26 = 48, H26 = 3, NEAR_X_26 = 3, MID_X_26 = 6;
                static constexpr std::array<int, 3> HORIZONS_26{6, 10, 14};
                const auto evalCityAt = [&](int hTurns, int cityX) {
                    ProductionModelInput inp;
                    inp.width = W26; inp.height = H26; inp.horizonTurns = hTurns;
                    inp.currentFunds = COST_INF; inp.planWorkBudget = TEST_WORK;
                    inp.grids.push_back(makeGrid(W26, H26, [](int, int) { return 1; }));
                    inp.templates = {makeAvTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF, 1, 1, -1, true, true, {0.0})};
                    inp.sites = {{.tile = {0, 1}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}}};
                    inp.properties = {{.tile = {cityX, 1}, .income = INC_CITY, .owner = OwnerSign::Neutral, .claimedTurn = hTurns}};
                    const std::array<TilePoint, 1> openSite{TilePoint{0, 1}};
                    return UnifiedProductionModel(inp).planBuilds(openSite, COST_INF);
                };
                static constexpr int OWN_NEAR_26 = 3, OWN_MID_26 = 4;
                bool allOk = true;
                for (const int hTurns : HORIZONS_26)
                {
                    const int farX = (hTurns - 2) * MP_INF;
                    const ProductionPlan farPlan = evalCityAt(hTurns, farX);
                    const ProductionPlan nearPlan = evalCityAt(hTurns, NEAR_X_26);
                    const ProductionPlan midPlan = evalCityAt(hTurns, MID_X_26);
                    const MilliFunds remNear = hTurns - OWN_NEAR_26;
                    const MilliFunds remMid = hTurns - OWN_MID_26;
                    const MilliFunds crossDiff = std::llabs(nearPlan.totalValue * remMid - midPlan.totalValue * remNear);
                    if (!farPlan.orders.empty() || farPlan.totalValue != 0 ||
                        nearPlan.totalValue <= midPlan.totalValue || midPlan.totalValue <= 0 ||
                        crossDiff > remNear + remMid)
                    {
                        allOk = false;
                    }
                }
                expect(allOk, "v5.14(5K-c) Law 26: dynamic horizon boundary (H=6,10,14) books 0 at ETA>=H and exact delay delta");
            }

            // Law 27 (Commit 5K-c): Defer (-1) floor prevents negative-ROI builds across own and 1:1 mirrored enemy models.
            {
                static constexpr int W27 = 8, H27 = 3, H_TURNS_27 = 10, OWN_FX_27 = 1, EN_FX_27 = 6;
                static constexpr double DMG_BAD_27 = 5.0, DMG_CRUSH_27 = 95.0;
                ProductionModelInput inp;
                inp.width = W27; inp.height = H27; inp.horizonTurns = H_TURNS_27;
                inp.currentFunds = COST_TANK; inp.planWorkBudget = TEST_WORK; inp.computeEnemySiteSurpluses = true;
                inp.grids.push_back(makeGrid(W27, H27, [](int, int) { return 1; }));
                ProductionUnitTemplate tankT = makeAvTmpl(QStringLiteral("LIGHT_TANK"), COST_TANK, MP_TANK, 1, 1, -1, true, false, {DMG_BAD_27, DMG_BAD_27});
                tankT.baseDamageVsEnemy = {DMG_BAD_27}; tankT.returnDamageFromEnemy = {DMG_CRUSH_27}; tankT.enemyFirstStrikeVsMe = {DMG_CRUSH_27};
                ProductionUnitTemplate megaT = makeAvTmpl(QStringLiteral("MEGATANK"), COST_HTANK, MP_HTANK, 1, 1, -1, true, false, {DMG_CRUSH_27, DMG_BAD_27});
                megaT.baseDamageVsEnemy = {DMG_BAD_27}; megaT.returnDamageFromEnemy = {DMG_CRUSH_27}; megaT.enemyFirstStrikeVsMe = {DMG_CRUSH_27};
                inp.templates = {tankT, megaT};
                inp.sites = {
                    {.tile = {OWN_FX_27, 1}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"),
                     .buildableTemplateIndices = {0}, .ownerAvailableFunds = COST_TANK, .ownerLiquidFunds = COST_TANK},
                    {.tile = {EN_FX_27, 1}, .owner = OwnerSign::Enemy, .buildingId = QStringLiteral("FACTORY"),
                     .buildableTemplateIndices = {0}, .ownerAvailableFunds = COST_TANK, .ownerLiquidFunds = COST_TANK},
                };
                inp.enemies = {{.tile = {3, 1}, .gridId = 0, .replacementCost = COST_HTANK, .hp = UNIFIED_PROD_FULL_HP, .movementPoints = MP_HTANK}};
                inp.friendlyCombatUnits = {{.tile = {4, 1}, .gridId = 0, .movementPoints = MP_HTANK, .canMoveAndFire = true,
                                            .liveCapital = COST_HTANK, .replacementCost = COST_HTANK, .templateIndex = 1}};
                const UnifiedProductionModel mdl(inp);
                const std::array<TilePoint, 1> ownSite27{TilePoint{OWN_FX_27, 1}};
                const std::array<TilePoint, 1> enemySite27{TilePoint{EN_FX_27, 1}};
                const ProductionPlan ownPlan = mdl.planBuilds(ownSite27, COST_TANK);
                const ProductionPlan enemyPlan = mdl.enemyPlanBuilds(enemySite27, COST_TANK);
                const std::string l27Msg = "v5.14(5K-c) Law 27: defer (-1) floor rejects negative-ROI builds for own & mirrored enemy [ownOrds=" +
                    std::to_string(ownPlan.orders.size()) + " ownTot=" + std::to_string(ownPlan.totalValue) +
                    " enOrds=" + std::to_string(enemyPlan.orders.size()) + " enTot=" + std::to_string(enemyPlan.totalValue) + "]";
                expect(ownPlan.orders.empty() && ownPlan.totalValue == ownPlan.saveOnlyValue &&
                           enemyPlan.orders.empty() && enemyPlan.totalValue == enemyPlan.saveOnlyValue,
                       l27Msg.c_str());
            }

            // Law 28 (Commit 5K-d): HQ elimination cascade isolates per-owner units in 3+P games and excludes HQ own-income double-count.
            {
                static constexpr int W28 = 9, H28 = 3, HQ_X_28 = 1, WALL_X_28 = 3, CITY_X_28 = 4, TANK_X_28 = 5, MEGA_X_28 = 6, HQ2_X_28 = 7;
                static constexpr MilliFunds COST_MEGA_28 = 28'000'000, EXPECTED_TANK_CASCADE_28 = 5'600'000, EXPECTED_CITY_CASCADE_28 = 8'000'000;
                static constexpr qint32 ID_CAP_28 = 9801, ID_TANK_28 = 9802, ID_MEGA_28 = 9803;
                const auto evalOwnHqRisk = [&](bool withAllyMega, bool withOwnCity) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W28; loc->height = H28;
                    loc->grids = {makeGrid(W28, H28, [](int x, int) { return x == WALL_X_28 ? IMPASSABLE_COST : 1; })};
                    loc->canRepairOnTerrain = [](int, TilePoint) { return false; };
                    auto pTank = makePawn(ID_TANK_28, {TANK_X_28, 1}, MP_TANK, COST_TANK, false, false, 0, 0);
                    auto pCap = makePawn(ID_CAP_28, {HQ_X_28, 1}, MP_INF, COST_INF, true, false, 0, 0);
                    pCap.capper = true;
                    loc->units = {pTank, pCap};
                    KnownUnit kTank = makeKnown({TANK_X_28, 1}, 0, MP_TANK, 1, 1, false, true, false);
                    KnownUnit kCap = makeKnown({HQ_X_28, 1}, 2, MP_INF, 1, 1, true, true, false);
                    kCap.canCapture = true; kCap.captureRate = CAP_FULL; kCap.capturePoints = CAP_HALF;
                    std::vector<KnownUnit> knowns{kTank, kCap};
                    std::vector<KnownUnitLink> idTiles{{ID_TANK_28, {TANK_X_28, 1}}, {ID_CAP_28, {HQ_X_28, 1}}};
                    if (withAllyMega)
                    {
                        auto pMega = makePawn(ID_MEGA_28, {MEGA_X_28, 1}, MP_HTANK, COST_MEGA_28, false, false, 0, 0);
                        loc->units.push_back(pMega);
                        knowns.push_back(makeKnown({MEGA_X_28, 1}, 1, MP_HTANK, 1, 1, false, true, false));
                        idTiles.push_back({ID_MEGA_28, TilePoint{MEGA_X_28, 1}});
                    }
                    const auto know = BattlefieldKnowledge::forTest(
                        W28, H28, knowns, 0, {Relation::Own, Relation::Allied, Relation::Enemy});
                    PropertyFacts hq0 = makeProp(HQ_X_28, 1, 0, false, ObjectiveKind::Headquarters);
                    hq0.capturePoints = CAP_HALF; hq0.capturerIndex = 1;
                    std::vector<PropertyFacts> props{hq0, makeProp(HQ2_X_28, 1, 1, false, ObjectiveKind::Headquarters)};
                    if (withOwnCity)
                        props.push_back(makeProp(CITY_X_28, 1, 0));
                    const auto built = buildProb(9800 + (withAllyMega ? 1 : 0) + (withOwnCity ? 2 : 0), idTiles,
                        {{0, ID_TANK_28, {makePosCand(0, {TANK_X_28, 1}, {TANK_X_28, 1}, COST_TANK)}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W28, H28, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, makeEmptyField(W28), props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    return ev.evaluate(std::array<int, 1>{0}).ownCaptureRisk;
                };
                const auto evalEnemyHqStock = [&](bool withEnemyBMega, bool withEnemyACity) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W28; loc->height = H28;
                    loc->grids = {makeGrid(W28, H28, [](int x, int) { return x == WALL_X_28 ? IMPASSABLE_COST : 1; })};
                    loc->canRepairOnTerrain = [](int, TilePoint) { return false; };
                    auto pCap = makePawn(ID_CAP_28, {0, 1}, MP_INF, COST_INF, false, false, 0, 0);
                    pCap.capper = true;
                    auto pTank = makePawn(ID_TANK_28, {TANK_X_28, 1}, MP_TANK, COST_TANK, true, false, 0, 0);
                    loc->units = {pCap, pTank};
                    KnownUnit kCap = makeKnown({0, 1}, 0, MP_INF, 1, 1, false, true, false);
                    kCap.canCapture = true; kCap.captureRate = CAP_FULL; kCap.capturePoints = 0;
                    KnownUnit kTank = makeKnown({TANK_X_28, 1}, 1, MP_TANK, 1, 1, true, true, false);
                    std::vector<KnownUnit> knowns{kCap, kTank};
                    std::vector<KnownUnitLink> idTiles{{ID_CAP_28, {0, 1}}, {ID_TANK_28, {TANK_X_28, 1}}};
                    if (withEnemyBMega)
                    {
                        auto pMega = makePawn(ID_MEGA_28, {MEGA_X_28, 1}, MP_HTANK, COST_MEGA_28, true, false, 0, 0);
                        loc->units.push_back(pMega);
                        knowns.push_back(makeKnown({MEGA_X_28, 1}, 2, MP_HTANK, 1, 1, true, true, false));
                        idTiles.push_back({ID_MEGA_28, TilePoint{MEGA_X_28, 1}});
                    }
                    const auto know = BattlefieldKnowledge::forTest(
                        W28, H28, knowns, 0, {Relation::Own, Relation::Enemy, Relation::Enemy});
                    PropertyFacts hq1 = makeProp(HQ_X_28, 1, 1, false, ObjectiveKind::Headquarters);
                    std::vector<PropertyFacts> props{hq1, makeProp(HQ2_X_28, 1, 2, false, ObjectiveKind::Headquarters)};
                    if (withEnemyACity)
                        props.push_back(makeProp(CITY_X_28, 1, 1));
                    const auto built = buildProb(9810 + (withEnemyBMega ? 1 : 0) + (withEnemyACity ? 2 : 0), idTiles,
                        {{0, ID_CAP_28, {makePosCand(0, {0, 1}, {0, 1}, COST_INF)}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W28, H28, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, makeEmptyField(W28), props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    return ev.evaluate(std::array<int, 1>{0}).postReplyStock;
                };
                const MilliFunds ownBase = evalOwnHqRisk(false, false);
                const MilliFunds ownAllyMega = evalOwnHqRisk(true, false);
                const MilliFunds ownWithCity = evalOwnHqRisk(false, true);
                const MilliFunds enBase = evalEnemyHqStock(false, false);
                const MilliFunds enBMega = evalEnemyHqStock(true, false);
                const MilliFunds enWithCity = evalEnemyHqStock(false, true);
                const MilliFunds ownCityDelta = ownWithCity - ownBase;
                const MilliFunds enCityDelta = enWithCity - enBase;
                const std::string l28Msg = "v5.14(5K-d) Law 28: HQ cascade isolates per-owner units and excludes HQ own-income double-count"
                    " [ownBase=" + std::to_string(ownBase) + " ownAllyMega=" + std::to_string(ownAllyMega) +
                    " ownCityD=" + std::to_string(ownCityDelta) + " enBase=" + std::to_string(enBase) +
                    " enBMega=" + std::to_string(enBMega) + " enCityD=" + std::to_string(enCityDelta) + "]";
                expect(ownBase == EXPECTED_TANK_CASCADE_28 && ownAllyMega == ownBase &&
                           ownCityDelta == EXPECTED_CITY_CASCADE_28 && enBase == ownBase &&
                           enBMega == enBase && enCityDelta == ownCityDelta,
                       l28Msg.c_str());
            }

            // Law 29 (Commit 5K-e): Conserved sequential capture -> post-capture combat (no overlap, max(screen,combat), claimedCoverage, bound-on==bound-off, 1:1 mirror).
            {
                static constexpr int W29 = 12, H29 = 3, H_LONG_29 = 8, H_SHORT_29 = 3;
                static constexpr int OWN_FX_29 = 0, OWN_CITY_X_29 = 2, EN_UNIT_X_29 = 4;
                static constexpr int EN_FX_29 = 11, EN_CITY_X_29 = 9, FR_UNIT_X_29 = 7;
                static constexpr MilliFunds COST_MECH_29 = 3'000'000, COST_TARG_29 = 7'000'000;
                static constexpr double DMG_MECH_29 = 65.0, RET_MECH_29 = 15.0, DMG_INF_29 = 5.0;
                const auto makeLaw29Input = [&](int horizon, bool withEnemy, bool withProtectedFriend,
                                                bool twoFactories, bool disableBounds, bool mirrored) {
                    ProductionModelInput inp;
                    inp.width = W29; inp.height = H29; inp.horizonTurns = horizon;
                    inp.currentFunds = twoFactories ? (2 * COST_MECH_29) : COST_MECH_29;
                    inp.nextTurnIncome = 0; inp.planWorkBudget = TEST_WORK;
                    inp.disableSearchBounds = disableBounds;
                    inp.computeEnemySiteSurpluses = mirrored;
                    inp.grids.push_back(makeGrid(W29, H29, [](int, int) { return 1; }));
                    ProductionUnitTemplate mechT = makeAvTmpl(
                        QStringLiteral("MECH"), COST_MECH_29, 2, 1, 1, -1, true, false, {DMG_MECH_29, DMG_INF_29, DMG_MECH_29});
                    mechT.canCapture = true; mechT.captureRate = CAP_FULL;
                    ProductionUnitTemplate infT = makeAvTmpl(
                        QStringLiteral("INFANTRY"), COST_INF, MP_INF, 1, 1, -1, true, false, {DMG_INF_29, DMG_INF_29, DMG_INF_29});
                    infT.canCapture = true; infT.captureRate = CAP_FULL;
                    ProductionUnitTemplate targT = makeAvTmpl(
                        QStringLiteral("LIGHT_TANK"), COST_TARG_29, 1, 1, 1, -1, true, false, {RET_MECH_29, DMG_MECH_29, RET_MECH_29});
                    if (withEnemy)
                    {
                        mechT.baseDamageVsEnemy = {DMG_MECH_29};
                        mechT.returnDamageFromEnemy = {RET_MECH_29};
                        mechT.enemyFirstStrikeVsMe = {RET_MECH_29};
                        mechT.counterDamageWhenStruck = {DMG_MECH_29};
                        infT.baseDamageVsEnemy = {DMG_INF_29};
                        infT.returnDamageFromEnemy = {DMG_MECH_29};
                        infT.enemyFirstStrikeVsMe = {DMG_MECH_29};
                        infT.counterDamageWhenStruck = {DMG_INF_29};
                        targT.baseDamageVsEnemy = {RET_MECH_29};
                        targT.returnDamageFromEnemy = {RET_MECH_29};
                        targT.enemyFirstStrikeVsMe = {RET_MECH_29};
                        targT.counterDamageWhenStruck = {RET_MECH_29};
                        inp.enemies = {{.tile = {EN_UNIT_X_29, 1}, .gridId = 0, .replacementCost = COST_TARG_29,
                                        .hp = UNIFIED_PROD_FULL_HP, .movementPoints = 1, .canMoveAndFire = true}};
                    }
                    inp.templates = {mechT, infT, targT};
                    const std::vector<int> buildList = twoFactories ? std::vector<int>{0, 1} : std::vector<int>{0};
                    inp.sites.push_back({.tile = {OWN_FX_29, 1}, .owner = OwnerSign::Ours,
                                         .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = buildList,
                                         .ownerAvailableFunds = inp.currentFunds, .ownerLiquidFunds = inp.currentFunds});
                    if (twoFactories)
                    {
                        inp.sites.push_back({.tile = {OWN_FX_29, 2}, .owner = OwnerSign::Ours,
                                             .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = buildList,
                                             .ownerAvailableFunds = inp.currentFunds, .ownerLiquidFunds = inp.currentFunds});
                    }
                    inp.properties.push_back({.tile = {OWN_CITY_X_29, 1}, .income = INC_CITY, .owner = OwnerSign::Neutral});
                    if (withProtectedFriend)
                    {
                        inp.friendlyDirectCapital = COST_TARG_29;
                        inp.friendlyDirectVehicleCount = 1;
                        inp.friendlyIndirectCount = 1;
                        inp.totalFriendlyCombatCapital = COST_TARG_29;
                    }
                    if (mirrored)
                    {
                        inp.sites.push_back({.tile = {EN_FX_29, 1}, .owner = OwnerSign::Enemy,
                                             .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = buildList,
                                             .ownerAvailableFunds = inp.currentFunds, .ownerLiquidFunds = inp.currentFunds});
                        inp.properties.push_back({.tile = {EN_CITY_X_29, 1}, .income = INC_CITY, .owner = OwnerSign::Neutral});
                        if (withEnemy)
                        {
                            inp.friendlyCombatUnits = {{.tile = {FR_UNIT_X_29, 1}, .gridId = 0, .movementPoints = 1,
                                                        .canMoveAndFire = true, .liveCapital = COST_TARG_29,
                                                        .replacementCost = COST_TARG_29, .templateIndex = 2}};
                        }
                    }
                    return inp;
                };
                const std::array<TilePoint, 1> ownSite1{TilePoint{OWN_FX_29, 1}};
                const std::array<TilePoint, 2> ownSites2{TilePoint{OWN_FX_29, 1}, TilePoint{OWN_FX_29, 2}};
                const std::array<TilePoint, 1> enSite1{TilePoint{EN_FX_29, 1}};
                const UnifiedProductionModel mdlCapOnly(makeLaw29Input(H_LONG_29, false, false, false, false, false));
                const UnifiedProductionModel mdlWithEn(makeLaw29Input(H_LONG_29, true, false, false, false, false));
                const UnifiedProductionModel mdlWithScr(makeLaw29Input(H_LONG_29, true, true, false, false, false));
                const UnifiedProductionModel mdlShortCap(makeLaw29Input(H_SHORT_29, false, false, false, false, false));
                const UnifiedProductionModel mdlShortEn(makeLaw29Input(H_SHORT_29, true, false, false, false, false));
                const UnifiedProductionModel mdlTwoCap(makeLaw29Input(H_LONG_29, false, false, true, false, false));
                const UnifiedProductionModel mdlTwoBoundOn(makeLaw29Input(H_LONG_29, true, false, true, false, false));
                const UnifiedProductionModel mdlTwoBoundOff(makeLaw29Input(H_LONG_29, true, false, true, true, false));
                const UnifiedProductionModel mdlMirror(makeLaw29Input(H_LONG_29, true, false, false, false, true));
                const ProductionPlan pCapOnly = mdlCapOnly.planBuilds(ownSite1, COST_MECH_29);
                const ProductionPlan pWithEn = mdlWithEn.planBuilds(ownSite1, COST_MECH_29);
                const ProductionPlan pWithScr = mdlWithScr.planBuilds(ownSite1, COST_MECH_29);
                const ProductionPlan pShortCap = mdlShortCap.planBuilds(ownSite1, COST_MECH_29);
                const ProductionPlan pShortEn = mdlShortEn.planBuilds(ownSite1, COST_MECH_29);
                const ProductionPlan pTwoCap = mdlTwoCap.planBuilds(ownSites2, 2 * COST_MECH_29);
                const ProductionPlan pTwoOn = mdlTwoBoundOn.planBuilds(ownSites2, 2 * COST_MECH_29);
                const ProductionPlan pTwoOff = mdlTwoBoundOff.planBuilds(ownSites2, 2 * COST_MECH_29);
                const ProductionPlan pMirOwn = mdlMirror.planBuilds(ownSite1, COST_MECH_29);
                const ProductionPlan pMirEn = mdlMirror.enemyPlanBuilds(enSite1, COST_MECH_29);
                const MilliFunds singleDelta = pWithEn.totalValue - pCapOnly.totalValue;
                const MilliFunds twoDelta = pTwoOn.totalValue - pTwoCap.totalValue;
                // Direct-from-site combat ceiling (t=1..7) must strictly exceed post-capture combat (t=3..7).
                const std::string l29Msg = "v5.14(5K-e) Law 29: sequential capture -> post-capture combat conserved"
                    " [capOnly=" + std::to_string(pCapOnly.totalValue) + " withEn=" + std::to_string(pWithEn.totalValue) +
                    " withScr=" + std::to_string(pWithScr.totalValue) + " shortCap=" + std::to_string(pShortCap.totalValue) +
                    " shortEn=" + std::to_string(pShortEn.totalValue) + " twoOn=" + std::to_string(pTwoOn.totalValue) +
                    " twoOff=" + std::to_string(pTwoOff.totalValue) + " mirOwn=" + std::to_string(pMirOwn.totalValue) +
                    " mirEn=" + std::to_string(pMirEn.totalValue) + "]";
                expect(pCapOnly.totalValue > 0 && pWithEn.totalValue > pCapOnly.totalValue &&
                           pWithScr.totalValue == pWithEn.totalValue &&
                           pShortEn.totalValue == pShortCap.totalValue &&
                           twoDelta > 0 && twoDelta < 2 * singleDelta &&
                           pTwoOn.totalValue == pTwoOff.totalValue && pTwoOn.orders.size() == pTwoOff.orders.size() &&
                           pMirOwn.totalValue == pMirEn.totalValue && pMirOwn.totalValue > pCapOnly.totalValue,
                       l29Msg.c_str());

                // Law 29b: exact bound-on == bound-off under defensive CO, damaged enemy kink, multi-shot covered capper, and indirect capper.
                {
                    static constexpr double DEF_CO_29B = 50.0, HP_HALF_29B = 5.0;
                    static constexpr double DMG_SOFT_29B = 30.0, RET_HEAVY_29B = 95.0, DMG_CAP_29B = 35.0;
                    static constexpr int IND_MIN_R_29B = 2, IND_MAX_R_29B = 3, FUT_MP_29B = 4;
                    ProductionModelInput edgeInp = makeLaw29Input(H_LONG_29, false, false, true, false, false);
                    edgeInp.nextTurnIncome = COST_MECH_29;
                    edgeInp.templates[0].defenseBonusPct = DEF_CO_29B;
                    edgeInp.templates[0].baseDamageVsEnemy = {DMG_SOFT_29B, DMG_CAP_29B};
                    edgeInp.templates[0].returnDamageFromEnemy = {RET_HEAVY_29B, RET_MECH_29};
                    edgeInp.templates[0].enemyFirstStrikeVsMe = {RET_HEAVY_29B, RET_MECH_29};
                    edgeInp.templates[0].counterDamageWhenStruck = {DMG_SOFT_29B, DMG_CAP_29B};
                    edgeInp.templates[1].canMoveAndFire = false;
                    edgeInp.templates[1].minRange = IND_MIN_R_29B;
                    edgeInp.templates[1].maxRange = IND_MAX_R_29B;
                    edgeInp.templates[1].movementPoints = 2;
                    edgeInp.templates[1].futureMovementPoints = FUT_MP_29B;
                    edgeInp.templates[1].baseDamageVsEnemy = {DMG_MECH_29, DMG_CAP_29B};
                    edgeInp.templates[1].returnDamageFromEnemy = {0.0, 0.0};
                    edgeInp.templates[1].enemyFirstStrikeVsMe = {RET_MECH_29, RET_MECH_29};
                    edgeInp.templates[1].counterDamageWhenStruck = {0.0, 0.0};
                    edgeInp.enemies = {
                        {.tile = {EN_UNIT_X_29, 1}, .gridId = 0, .replacementCost = COST_TARG_29,
                         .hp = HP_HALF_29B, .movementPoints = 1, .canMoveAndFire = true},
                        {.tile = {EN_UNIT_X_29, 2}, .gridId = 0, .replacementCost = COST_MECH_29,
                         .hp = UNIFIED_PROD_FULL_HP, .movementPoints = 1, .canMoveAndFire = true,
                         .canCapture = true, .captureRate = CAP_FULL}};
                    ProductionModelInput edgeOff = edgeInp;
                    edgeOff.disableSearchBounds = true;
                    const ProductionPlan pEdgeOn = UnifiedProductionModel(edgeInp).planBuilds(ownSites2, 2 * COST_MECH_29);
                    const ProductionPlan pEdgeOff = UnifiedProductionModel(edgeOff).planBuilds(ownSites2, 2 * COST_MECH_29);
                    const std::string l29bMsg = "v5.14(5K-e) Law 29b: residual ceiling admissibility under defCO/kink/capper/indirect"
                        " [on=" + std::to_string(pEdgeOn.totalValue) + " off=" + std::to_string(pEdgeOff.totalValue) + "]";
                    expect(!pEdgeOn.budgetExhausted && !pEdgeOff.budgetExhausted &&
                               pEdgeOn.totalValue == pEdgeOff.totalValue && pEdgeOn.orders.size() == pEdgeOff.orders.size(),
                           l29bMsg.c_str());
                }
            }

            // Law 30a (Commit 5K-g): BUILDINGLIMIT trailing neutral defense, enemy double-swing, 1:1 mirror, and evalStrategicProps.
            {
                static constexpr int W30 = 10, H30 = 3;
                static constexpr MilliFunds WIN_PROP_30 = 2'000'000, LOSS_PROP_30 = 12'000'000;
                ProductionModelInput inp;
                inp.width = W30; inp.height = H30; inp.horizonTurns = HORIZON_STD;
                inp.currentFunds = COST_INF; inp.nextTurnIncome = INC_CITY; inp.planWorkBudget = TEST_WORK;
                inp.grids.push_back(makeGrid(W30, H30, [](int, int) { return 1; }));
                ProductionUnitTemplate infT = makeAvTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF, 1, 1, -1, true, false, {55.0});
                infT.canCapture = true; infT.captureRate = CAP_FULL;
                inp.templates = {infT};
                // Trailing neutral city: win=0 (or small), enemy loss=12M; enemy city: double swing (win + loss).
                inp.properties.push_back({.tile = {4, 1}, .income = INC_CITY, .owner = OwnerSign::Neutral,
                                          .hqEliminationValue = 0, .enemyCaptureLossValue = LOSS_PROP_30});
                inp.properties.push_back({.tile = {7, 1}, .income = INC_CITY, .owner = OwnerSign::Enemy,
                                          .hqEliminationValue = WIN_PROP_30 + LOSS_PROP_30, .enemyCaptureLossValue = 0});
                const UnifiedProductionModel prodMdl(inp);
                const MilliFunds neutOwn = prodMdl.combatBonusCaptureValue({4, 1}, 0, HORIZON_STD, false, true);
                const MilliFunds neutEn = prodMdl.combatBonusCaptureValue({4, 1}, 0, HORIZON_STD, true, true);
                const MilliFunds enCityOwn = prodMdl.combatBonusCaptureValue({7, 1}, 0, HORIZON_STD, false, true);
                const MilliFunds enCityEn = prodMdl.combatBonusCaptureValue({7, 1}, 0, HORIZON_STD, true, true);
                const auto stratTiles = prodMdl.strategicCaptureTiles();
                const bool neutInStrat = std::ranges::any_of(stratTiles, [](const auto & pr) {
                    return pr.first == TilePoint{4, 1};
                });
                std::int64_t mirWork = TEST_WORK;
                const ProductionModelInput mirInp = UnifiedProductionInternalAccess::buildMirroredEnemyInput(inp, &mirWork);
                const bool mirSwapOk = mirInp.properties.size() == 2 &&
                    mirInp.properties[0].hqEliminationValue == LOSS_PROP_30 &&
                    mirInp.properties[0].enemyCaptureLossValue == 0 &&
                    mirInp.properties[1].hqEliminationValue == 0 &&
                    mirInp.properties[1].enemyCaptureLossValue == WIN_PROP_30 + LOSS_PROP_30;
                // Verify UnifiedTeamEvaluator places the trailing neutral city into evalStrategicProps.
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W30; loc->height = H30;
                loc->grids.push_back(makeGrid(W30, H30, [](int, int) { return 1; }));
                loc->weapon = [](int, int, int) { return 0.0; };
                loc->defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                static constexpr int ID_FR_30 = 1, ID_EN_30 = 2;
                auto pFr30 = makePawn(ID_FR_30, {0, 1}, MP_INF, COST_INF, false, false, 0, 0);
                pFr30.capper = true;
                auto pEn30 = makePawn(ID_EN_30, {5, 1}, MP_INF, COST_INF, true, false, 0, 0);
                pEn30.capper = true;
                loc->units = {pFr30, pEn30};
                KnownUnit kFr30 = makeKnown({0, 1}, 0, MP_INF, 1, 1, false, true, false);
                kFr30.canCapture = true; kFr30.captureRate = CAP_FULL; kFr30.unitId = QStringLiteral("INFANTRY");
                KnownUnit kEn30 = makeKnown({5, 1}, 1, MP_INF, 1, 1, false, true, false);
                kEn30.canCapture = true; kEn30.captureRate = CAP_FULL; kEn30.unitId = QStringLiteral("INFANTRY");
                const std::vector<KnownUnit> knowns{kFr30, kEn30};
                const auto know = BattlefieldKnowledge::forTest(W30, H30, knowns, 0, {Relation::Own, Relation::Enemy});
                const std::vector<PropertyFacts> props{makeProp(4, 1, -1)};
                const std::vector<KnownUnitLink> links30{{ID_FR_30, {0, 1}}, {ID_EN_30, {5, 1}}};
                const auto built = buildProb(9820, links30,
                    {{0, ID_FR_30, {makePosCand(0, {0, 1}, {0, 1}, COST_INF)}}}, {NO_STOCK_ROW});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W30, H30, loc);
                UnifiedTeamEvaluator evNoProd(*built.problem, know, makeEmptyField(W30), props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn(), nullptr);
                UnifiedTeamEvaluator evWithProd(*built.problem, know, makeEmptyField(W30), props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn(), &prodMdl);
                const MilliFunds stockNoProd = evNoProd.evaluate(std::array<int, 1>{0}).postReplyStock;
                const MilliFunds stockWithProd = evWithProd.evaluate(std::array<int, 1>{0}).postReplyStock;
                const std::string l30aMsg = "v5.14(5K-g) Law 30a: BUILDINGLIMIT trailing neutral defense + double swing + mirror"
                    " [neutOwn=" + std::to_string(neutOwn) + " neutEn=" + std::to_string(neutEn) +
                    " enOwn=" + std::to_string(enCityOwn) + " enEn=" + std::to_string(enCityEn) +
                    " sNoP=" + std::to_string(stockNoProd) + " sWithP=" + std::to_string(stockWithProd) + "]";
                expect(neutOwn == 0 && neutEn == LOSS_PROP_30 &&
                           enCityOwn == WIN_PROP_30 + LOSS_PROP_30 && enCityEn == 0 &&
                           neutInStrat && mirSwapOk && stockWithProd < stockNoProd,
                       l30aMsg.c_str());
            }

            // Law 30b (Commit 5K-g): Victory-rule unit stake 1:1 mirror (ELIMINATION/COUNITLOST) & FIRSTHQ multi-HQ guard.
            {
                static constexpr int W30B = 10, H30B = 5;
                static constexpr MilliFunds STAKE_30B = 15'000'000;
                static constexpr double HALF_HP_30B = 6.0;
                ProductionModelInput inp;
                inp.width = W30B; inp.height = H30B; inp.horizonTurns = HORIZON_STD;
                inp.currentFunds = COST_TANK; inp.nextTurnIncome = INC_CITY; inp.planWorkBudget = TEST_WORK;
                inp.grids.push_back(makeGrid(W30B, H30B, [](int, int) { return 1; }));
                const ProductionUnitTemplate tankT = makeAvTmpl(QStringLiteral("LIGHT_TANK"), COST_TANK, MP_TANK, 1, 1, -1, true, false, {55.0});
                inp.templates = {tankT};
                inp.templates[0].baseDamageVsEnemy = {55.0};
                inp.templates[0].returnDamageFromEnemy = {55.0};
                inp.templates[0].enemyFirstStrikeVsMe = {55.0};
                inp.templates[0].counterDamageWhenStruck = {55.0};
                const MilliFunds boostedCost = COST_TANK + STAKE_30B;
                const MilliFunds boostedLive = static_cast<MilliFunds>(std::llround(
                    static_cast<double>(boostedCost) * (HALF_HP_30B / UNIFIED_PROD_FULL_HP)));
                inp.enemies = {{.tile = {8, 1}, .gridId = 0, .replacementCost = boostedCost,
                                .hp = HALF_HP_30B, .movementPoints = MP_TANK, .canMoveAndFire = true}};
                inp.friendlyCombatUnits = {{.tile = {1, 1}, .gridId = 0, .movementPoints = MP_TANK,
                                            .canMoveAndFire = true, .liveCapital = boostedLive,
                                            .replacementCost = boostedCost, .templateIndex = 0}};
                std::int64_t mirWork = TEST_WORK;
                const ProductionModelInput mir = UnifiedProductionInternalAccess::buildMirroredEnemyInput(inp, &mirWork);
                const bool unitStakeMirrorOk = mir.enemies.size() == 1 &&
                    mir.enemies[0].replacementCost == boostedCost &&
                    std::abs(mir.enemies[0].hp - HALF_HP_30B) < 0.01 &&
                    mir.friendlyCombatUnits.size() == 1 &&
                    mir.friendlyCombatUnits[0].replacementCost == boostedCost &&
                    mir.friendlyCombatUnits[0].liveCapital == boostedLive;

                // FIRSTHQ multi-HQ: losing 2nd own HQ (0,3) triggers ForcedLoss; guarding (0,3) keeps Unresolved.
                const auto evalMultiHq = [&](bool guardSecondHq) {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W30B; loc->height = H30B;
                    loc->hqVictoryRuleActive = true;
                    loc->firstHqVictoryRule = true;
                    loc->losingOwnHqs = {{0, 1}, {0, 3}};
                    loc->grids.push_back(makeGrid(W30B, H30B, [](int, int) { return 1; }));
                    loc->weapon = [](int, int, int) { return 0.0; };
                    loc->defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                    static constexpr int ID_G_30B = 1, ID_EC_30B = 2;
                    const TilePoint gPos = guardSecondHq ? TilePoint{0, 3} : TilePoint{0, 1};
                    auto pG30 = makePawn(ID_G_30B, gPos, MP_INF, COST_INF, false, false, 0, 0);
                    pG30.capper = true; pG30.hasNativeWeapon = false;
                    auto pEc30 = makePawn(ID_EC_30B, {2, 3}, MP_INF, COST_INF, true, false, 0, 0);
                    pEc30.capper = true;
                    loc->units = {pG30, pEc30};
                    KnownUnit kG30 = makeKnown(gPos, 0, MP_INF, 1, 1, false, true, false);
                    kG30.canCapture = true; kG30.captureRate = CAP_FULL; kG30.unitId = QStringLiteral("INFANTRY");
                    KnownUnit kEc30 = makeKnown({2, 3}, 1, MP_INF, 1, 1, true, true, false);
                    kEc30.canCapture = true; kEc30.captureRate = CAP_FULL; kEc30.unitId = QStringLiteral("INFANTRY");
                    const std::vector<KnownUnit> knowns{kG30, kEc30};
                    const auto know = BattlefieldKnowledge::forTest(W30B, H30B, knowns, 0, {Relation::Own, Relation::Enemy});
                    const std::vector<PropertyFacts> props{
                        makeProp(0, 1, 0, false, ObjectiveKind::Headquarters),
                        makeProp(0, 3, 0, false, ObjectiveKind::Headquarters)};
                    const std::vector<KnownUnitLink> links30b{{ID_G_30B, gPos}, {ID_EC_30B, {2, 3}}};
                    const auto built = buildProb(9825 + (guardSecondHq ? 1 : 0), links30b,
                        {{0, ID_G_30B, {makePosCand(0, gPos, gPos, COST_INF)}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W30B, H30B, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, makeEmptyField(W30B), props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    return std::get<0>(ev.evaluate(std::array<int, 1>{0}).worstHqRank);
                };
                const TerminalClass tcUnguarded2nd = evalMultiHq(false);
                const TerminalClass tcGuarded2nd = evalMultiHq(true);
                const std::string l30bMsg = "v5.14(5K-g) Law 30b: unit stake 1:1 mirror & FIRSTHQ multi-HQ guard"
                    " [mirOk=" + std::to_string(unitStakeMirrorOk) +
                    " unguarded2nd=" + std::to_string(static_cast<int>(tcUnguarded2nd)) +
                    " guarded2nd=" + std::to_string(static_cast<int>(tcGuarded2nd)) + "]";
                expect(unitStakeMirrorOk && tcUnguarded2nd == TerminalClass::ForcedLoss &&
                           tcGuarded2nd == TerminalClass::Unresolved,
                       l30bMsg.c_str());
            }

            // Law 30c (Commit 5K-g): True Unstoppable Mate-in-k (ForcedWin/ForcedLoss, pace preference, zero false positives).
            {
                static constexpr int W30C = 12, H30C = 3;
                static constexpr int OWN_HQ_X = 0, EN_HQ_X = 10;
                const auto evalMateScenario = [&](TilePoint ownCapPos, bool withEnemyDef, bool withEnemyFac,
                                                  bool withEnemyCap, bool hqRuleOn) {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W30C; loc->height = H30C;
                    loc->hqVictoryRuleActive = hqRuleOn;
                    loc->winningEnemyHqs = {{EN_HQ_X, 1}};
                    loc->losingOwnHqs = {{OWN_HQ_X, 1}};
                    loc->grids.push_back(makeGrid(W30C, H30C, [](int, int) { return 1; }));
                    loc->defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                    static constexpr int ID_OC = 1, ID_ED = 2, ID_EC = 3;
                    std::vector<KnownUnit> knowns;
                    std::vector<KnownUnitLink> idTiles;
                    auto pOc = makePawn(ID_OC, ownCapPos, MP_INF, COST_INF, false, false, 0, 0);
                    pOc.capper = true;
                    loc->units.push_back(pOc);
                    KnownUnit kOc = makeKnown(ownCapPos, 0, MP_INF, 1, 1, true, true, false);
                    kOc.canCapture = true; kOc.captureRate = CAP_FULL; kOc.unitId = QStringLiteral("INFANTRY");
                    knowns.push_back(kOc);
                    idTiles.push_back({ID_OC, ownCapPos});
                    if (withEnemyDef)
                    {
                        auto pEd = makePawn(ID_ED, {EN_HQ_X + 1, 1}, MP_TANK, COST_TANK, true, false, 0, 0);
                        pEd.hasNativeWeapon = true;
                        loc->units.push_back(pEd);
                        KnownUnit kEd = makeKnown({EN_HQ_X + 1, 1}, 1, MP_TANK, 1, 1, true, true, false);
                        kEd.unitId = QStringLiteral("LIGHT_TANK");
                        knowns.push_back(kEd);
                        idTiles.push_back({ID_ED, TilePoint{EN_HQ_X + 1, 1}});
                    }
                    if (withEnemyCap)
                    {
                        auto pEc = makePawn(ID_EC, {2, 1}, MP_INF, COST_INF, true, false, 0, 0);
                        pEc.capper = true;
                        loc->units.push_back(pEc);
                        KnownUnit kEc = makeKnown({2, 1}, 1, MP_INF, 1, 1, true, true, false);
                        kEc.canCapture = true; kEc.captureRate = CAP_FULL; kEc.unitId = QStringLiteral("INFANTRY");
                        knowns.push_back(kEc);
                        idTiles.push_back({ID_EC, TilePoint{2, 1}});
                    }
                    loc->weapon = [withEnemyDef](int a, int b, int dist) {
                        if (dist != 1)
                            return 0.0;
                        if (withEnemyDef && a == 1 && b == 0)
                            return 75.0;
                        return 0.0;
                    };
                    const auto know = BattlefieldKnowledge::forTest(W30C, H30C, knowns, 0, {Relation::Own, Relation::Enemy});
                    const std::vector<PropertyFacts> props{
                        makeProp(OWN_HQ_X, 1, 0, false, ObjectiveKind::Headquarters),
                        makeProp(EN_HQ_X, 1, 1, false, ObjectiveKind::Headquarters)};
                    std::optional<UnifiedProductionModel> prodOpt;
                    if (withEnemyFac)
                    {
                        ProductionModelInput pInp;
                        pInp.width = W30C; pInp.height = H30C; pInp.horizonTurns = HORIZON_STD;
                        pInp.currentFunds = COST_INF; pInp.nextTurnIncome = INC_CITY; pInp.planWorkBudget = TEST_WORK;
                        pInp.grids.push_back(makeGrid(W30C, H30C, [](int, int) { return 1; }));
                        ProductionUnitTemplate infT = makeAvTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF, 1, 1, -1, true, false, {55.0});
                        infT.canCapture = true; infT.captureRate = CAP_FULL;
                        pInp.templates = {infT};
                        pInp.sites.push_back({.tile = {EN_HQ_X + 1, 1}, .owner = OwnerSign::Enemy,
                                              .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0},
                                              .ownerAvailableFunds = COST_INF, .ownerLiquidFunds = COST_INF, .ownerIncome = INC_CITY});
                        prodOpt.emplace(pInp);
                    }
                    const auto built = buildProb(9830 + (withEnemyDef ? 1 : 0) + (withEnemyFac ? 2 : 0) +
                                                     (withEnemyCap ? 4 : 0) + (hqRuleOn ? 8 : 0),
                        idTiles, {{0, ID_OC, {makePosCand(0, ownCapPos, ownCapPos, COST_INF)}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W30C, H30C, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, makeEmptyField(W30C), props, *loc, board, 1, work,
                                            neutralHqFn(), zeroSlotsFn(), prodOpt ? &*prodOpt : nullptr);
                    return ev.evaluate(std::array<int, 1>{0});
                };
                const UnifiedTeamScore scFastWin = evalMateScenario({8, 1}, false, false, false, true);
                const UnifiedTeamScore scSlowWin = evalMateScenario({5, 1}, false, false, false, true);
                const UnifiedTeamScore scWithDef = evalMateScenario({8, 1}, true, false, false, true);
                const UnifiedTeamScore scWithFac = evalMateScenario({5, 1}, false, true, false, true);
                const UnifiedTeamScore scEnemyMate = evalMateScenario({0, 2}, false, false, true, true);
                // Tied mate turn (own F2 vs enemy E1 -> E1 < F2 => ForcedLoss; own F1 vs enemy E1 => ForcedWin).
                const UnifiedTeamScore scEnemyFaster = evalMateScenario({8, 1}, false, false, true, true);
                const UnifiedTeamScore scTieWin = evalMateScenario({10, 1}, false, false, true, true);
                const UnifiedTeamScore scNoRule = evalMateScenario({8, 1}, false, false, false, false);

                // Law 30c-extra: mobile indirect defender, en-route bridge blocker, and Fog of War must stay Unresolved.
                const auto evalExtraEdge = [&](bool mobileIndirect, bool bridgeBlocker, bool fogOn) {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W30C; loc->height = H30C;
                    loc->hqVictoryRuleActive = true;
                    loc->fogOfWarActive = fogOn;
                    loc->winningEnemyHqs = {{EN_HQ_X, 1}};
                    loc->losingOwnHqs = {{OWN_HQ_X, 1}};
                    loc->grids.push_back(makeGrid(W30C, H30C, [bridgeBlocker](int x, int y) {
                        if (bridgeBlocker && x == 6 && y != 1)
                            return IMPASSABLE_COST;
                        return 1;
                    }));
                    loc->defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                    static constexpr int ID_OC_E = 1, ID_DEF_E = 2;
                    const TilePoint capPos = bridgeBlocker ? TilePoint{4, 1} : TilePoint{5, 1};
                    auto pOc = makePawn(ID_OC_E, capPos, MP_INF, COST_INF, false, false, 0, 0);
                    pOc.capper = true;
                    loc->units.push_back(pOc);
                    KnownUnit kOc = makeKnown(capPos, 0, MP_INF, 1, 1, true, true, false);
                    kOc.canCapture = true; kOc.captureRate = CAP_FULL; kOc.unitId = QStringLiteral("INFANTRY");
                    std::vector<KnownUnit> knowns{kOc};
                    std::vector<KnownUnitLink> links{{ID_OC_E, capPos}};
                    if (mobileIndirect)
                    {
                        auto pArt = makePawn(ID_DEF_E, {EN_HQ_X - 5, 2}, MP_ARTY, COST_ARTY, true, false, 0, 0);
                        pArt.hasNativeWeapon = true;
                        loc->units.push_back(pArt);
                        KnownUnit kArt = makeKnown({EN_HQ_X - 5, 2}, 1, MP_ARTY, ARTY_MIN_R, ARTY_MAX_R, true, false, false);
                        kArt.unitId = QStringLiteral("ARTILLERY");
                        knowns.push_back(kArt);
                        links.push_back({ID_DEF_E, TilePoint{EN_HQ_X - 5, 2}});
                    }
                    else if (bridgeBlocker)
                    {
                        auto pBlk = makePawn(ID_DEF_E, {5, 2}, 2, COST_INF, true, false, 0, 0);
                        pBlk.hasNativeWeapon = false;
                        loc->units.push_back(pBlk);
                        KnownUnit kBlk = makeKnown({5, 2}, 1, 2, 1, 1, false, true, false);
                        kBlk.unitId = QStringLiteral("APC");
                        knowns.push_back(kBlk);
                        links.push_back({ID_DEF_E, TilePoint{5, 2}});
                    }
                    loc->weapon = [mobileIndirect](int a, int b, int dist) {
                        if (mobileIndirect && a == 1 && b == 0 && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R)
                            return 90.0;
                        return 0.0;
                    };
                    const auto know = BattlefieldKnowledge::forTest(W30C, H30C, knowns, 0, {Relation::Own, Relation::Enemy});
                    const std::vector<PropertyFacts> props{
                        makeProp(OWN_HQ_X, 1, 0, false, ObjectiveKind::Headquarters),
                        makeProp(EN_HQ_X, 1, 1, false, ObjectiveKind::Headquarters)};
                    const auto built = buildProb(9850 + (mobileIndirect ? 1 : 0) + (bridgeBlocker ? 2 : 0) + (fogOn ? 4 : 0),
                        links, {{0, ID_OC_E, {makePosCand(0, capPos, capPos, COST_INF)}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W30C, H30C, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, makeEmptyField(W30C), props, *loc, board, 1, work,
                                            neutralHqFn(), zeroSlotsFn());
                    return std::get<0>(ev.evaluate(std::array<int, 1>{0}).worstHqRank);
                };
                const TerminalClass tcMobInd = evalExtraEdge(true, false, false);
                const TerminalClass tcBridge = evalExtraEdge(false, true, false);
                const TerminalClass tcFog = evalExtraEdge(false, false, true);
                // Active own capper at (10,1) with carried=10 finishes on F1 (turn 1); enemy capper at (2,1) arrives E0 finishes E1 (turn 1) -> F1 <= E1 => ForcedWin!
                const auto evalExactTie = [&]() {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W30C; loc->height = H30C;
                    loc->hqVictoryRuleActive = true;
                    loc->winningEnemyHqs = {{EN_HQ_X, 1}};
                    loc->losingOwnHqs = {{OWN_HQ_X, 1}};
                    loc->grids.push_back(makeGrid(W30C, H30C, [](int, int) { return 1; }));
                    loc->weapon = [](int, int, int) { return 0.0; };
                    loc->defense = [](int, TilePoint) { return TerrainDefenseRule{}; };
                    static constexpr int ID_OC_T = 1, ID_EC_T = 2;
                    auto pOc = makePawn(ID_OC_T, {EN_HQ_X, 1}, MP_INF, COST_INF, false, false, 0, 0);
                    pOc.capper = true;
                    auto pEc = makePawn(ID_EC_T, {2, 1}, MP_INF, COST_INF, true, false, 0, 0);
                    pEc.capper = true;
                    loc->units = {pOc, pEc};
                    KnownUnit kOc = makeKnown({EN_HQ_X, 1}, 0, MP_INF, 1, 1, false, true, false);
                    kOc.canCapture = true; kOc.captureRate = CAP_FULL; kOc.capturePoints = CAP_FULL; kOc.unitId = QStringLiteral("INFANTRY");
                    KnownUnit kEc = makeKnown({2, 1}, 1, MP_INF, 1, 1, false, true, false);
                    kEc.canCapture = true; kEc.captureRate = CAP_FULL; kEc.unitId = QStringLiteral("INFANTRY");
                    const auto know = BattlefieldKnowledge::forTest(W30C, H30C, {kOc, kEc}, 0, {Relation::Own, Relation::Enemy});
                    const std::vector<PropertyFacts> props{
                        makeProp(OWN_HQ_X, 1, 0, false, ObjectiveKind::Headquarters),
                        makeProp(EN_HQ_X, 1, 1, false, ObjectiveKind::Headquarters)};
                    auto capCand = makePosCand(0, {EN_HQ_X, 1}, {EN_HQ_X, 1}, COST_INF);
                    capCand.bundle.components.push_back(captureComponent({
                        .income = {INC_CITY, INC_CITY}, .ownerBefore = OwnerSign::Enemy,
                        .ownerAfter = OwnerSign::Ours, .turnsUntilOwned = 1}));
                    const auto built = buildProb(9860, {{ID_OC_T, {EN_HQ_X, 1}}, {ID_EC_T, {2, 1}}},
                        {{0, ID_OC_T, {capCand}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W30C, H30C, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, makeEmptyField(W30C), props, *loc, board, 1, work,
                                            neutralHqFn(), zeroSlotsFn());
                    return std::get<0>(ev.evaluate(std::array<int, 1>{0}).worstHqRank);
                };
                const TerminalClass tcExactTie = evalExactTie();
                (void)scTieWin;
                const std::string l30cMsg = "v5.14(5K-g) Law 30c: unstoppable mate-in-k ForcedWin/ForcedLoss vs Unresolved"
                    " [fast=(" + std::to_string(static_cast<int>(std::get<0>(scFastWin.worstHqRank))) + "," +
                    std::to_string(std::get<1>(scFastWin.worstHqRank)) + ") slow=(" +
                    std::to_string(static_cast<int>(std::get<0>(scSlowWin.worstHqRank))) + "," +
                    std::to_string(std::get<1>(scSlowWin.worstHqRank)) + ") def=" +
                    std::to_string(static_cast<int>(std::get<0>(scWithDef.worstHqRank))) + " fac=" +
                    std::to_string(static_cast<int>(std::get<0>(scWithFac.worstHqRank))) + " en=" +
                    std::to_string(static_cast<int>(std::get<0>(scEnemyMate.worstHqRank))) + " enFast=" +
                    std::to_string(static_cast<int>(std::get<0>(scEnemyFaster.worstHqRank))) + " exactTie=" +
                    std::to_string(static_cast<int>(tcExactTie)) + " noRule=" +
                    std::to_string(static_cast<int>(std::get<0>(scNoRule.worstHqRank))) + " mobInd=" +
                    std::to_string(static_cast<int>(tcMobInd)) + " bridge=" +
                    std::to_string(static_cast<int>(tcBridge)) + " fog=" +
                    std::to_string(static_cast<int>(tcFog)) + "]";
                expect(std::get<0>(scFastWin.worstHqRank) == TerminalClass::ForcedWin &&
                           std::get<0>(scSlowWin.worstHqRank) == TerminalClass::ForcedWin &&
                           std::get<1>(scFastWin.worstHqRank) > std::get<1>(scSlowWin.worstHqRank) &&
                           scFastWin.strictlyBetterThan(scSlowWin) &&
                           std::get<0>(scWithDef.worstHqRank) == TerminalClass::Unresolved &&
                           std::get<0>(scWithFac.worstHqRank) == TerminalClass::Unresolved &&
                           std::get<0>(scEnemyMate.worstHqRank) == TerminalClass::ForcedLoss &&
                           std::get<0>(scEnemyFaster.worstHqRank) == TerminalClass::ForcedLoss &&
                           tcExactTie == TerminalClass::ForcedWin &&
                           std::get<0>(scNoRule.worstHqRank) == TerminalClass::Unresolved &&
                           tcMobInd == TerminalClass::Unresolved &&
                           tcBridge == TerminalClass::Unresolved &&
                           tcFog == TerminalClass::Unresolved,
                       l30cMsg.c_str());
            }

            // Law 31 (HP1-b2): First STEALTHBOMBER prices affordable enemy Airport FIGHTER factory-counter risk regardless of large enemy ground army.
            {
                static constexpr int W31 = 16;
                static constexpr int H31 = 3;
                static constexpr int ROW31 = 1;
                static constexpr int HOR31 = 10;
                static constexpr int MP_STEALTH = 6;
                static constexpr int MP_FTR = 9;
                static constexpr int MP_TANK31 = 6;
                static constexpr int UNIT_TYPE_AIR31 = 2;
                static constexpr int UNIT_TYPE_GROUND31 = 1;
                static constexpr MilliFunds COST_STEALTH = 24'000'000;
                static constexpr MilliFunds COST_FTR = 20'000'000;
                static constexpr MilliFunds COST_HVY = 16'000'000;
                static constexpr MilliFunds BUDGET_31 = 24'000'000;
                static constexpr MilliFunds INC_RICH = 20'000'000;
                static constexpr MilliFunds INC_SAVING = 5'000'000;
                static constexpr MilliFunds INC_BROKE = 1'000'000;
                static constexpr double STEALTH_VS_GROUND = 75.0;
                static constexpr double STEALTH_VS_FTR = 45.0;
                static constexpr double FTR_VS_STEALTH = 85.0;
                static constexpr double FTR_VS_FTR = 55.0;
                static constexpr int EN_ARMY_COUNT = 4;

                const auto evalStealthGain = [&](bool hasEnemyAirport, MilliFunds enemyFunds, MilliFunds enemyIncome, bool mirrored) -> MilliFunds {
                    MobilityCostGrid g(W31, H31);
                    for (int y = 0; y < H31; ++y)
                        for (int x = 0; x < W31; ++x)
                            g.setTileCost(x, y, 1);
                    ProductionModelInput inp;
                    inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                    inp.width = W31;
                    inp.height = H31;
                    inp.horizonTurns = HOR31;
                    inp.currentFunds = BUDGET_31;
                    inp.nextTurnIncome = enemyIncome;
                    inp.grids = {g};

                    ProductionUnitTemplate stealthT;
                    stealthT.unitId = QStringLiteral("STEALTHBOMBER");
                    stealthT.cost = COST_STEALTH;
                    stealthT.movementPoints = MP_STEALTH;
                    stealthT.hasWeapons = true;
                    stealthT.isStealthCapable = true;
                    stealthT.bypassesGroundDefense = true;
                    stealthT.unitType = UNIT_TYPE_AIR31;
                    stealthT.gridId = 0;
                    stealthT.baseDamageVsEnemy.assign(EN_ARMY_COUNT, STEALTH_VS_GROUND);
                    stealthT.returnDamageFromEnemy.assign(EN_ARMY_COUNT, 0.0);
                    stealthT.enemyCanAttackStealthedMe.assign(EN_ARMY_COUNT, 0);
                    stealthT.baseDamageVsTemplate = {STEALTH_VS_FTR, STEALTH_VS_FTR};
                    stealthT.canAttackStealthedTemplate = {1, 1};

                    ProductionUnitTemplate ftrT;
                    ftrT.unitId = QStringLiteral("FIGHTER");
                    ftrT.cost = COST_FTR;
                    ftrT.movementPoints = MP_FTR;
                    ftrT.hasWeapons = true;
                    ftrT.bypassesGroundDefense = true;
                    ftrT.unitType = UNIT_TYPE_AIR31;
                    ftrT.gridId = 0;
                    ftrT.baseDamageVsEnemy.assign(EN_ARMY_COUNT, 0.0);
                    ftrT.returnDamageFromEnemy.assign(EN_ARMY_COUNT, 0.0);
                    ftrT.baseDamageVsTemplate = {FTR_VS_STEALTH, FTR_VS_FTR};
                    ftrT.canAttackStealthedTemplate = {1, 1};

                    inp.templates = {stealthT, ftrT};
                    const int ownX = mirrored ? (W31 - 2) : 1;
                    const int enX = mirrored ? 1 : (W31 - 2);
                    inp.sites.push_back(UnifiedProductionSite{
                        .tile = {ownX, ROW31}, .owner = OwnerSign::Ours,
                        .buildingId = QStringLiteral("AIRPORT"), .buildableTemplateIndices = {0}});
                    if (hasEnemyAirport)
                    {
                        UnifiedProductionSite enSite;
                        enSite.tile = {enX, ROW31};
                        enSite.owner = OwnerSign::Enemy;
                        enSite.buildingId = QStringLiteral("AIRPORT");
                        enSite.buildableTemplateIndices = {0, 1};
                        enSite.ownerIncome = enemyIncome;
                        enSite.ownerAvailableFunds = enemyFunds;
                        enSite.ownerLiquidFunds = enemyFunds;
                        inp.sites.push_back(std::move(enSite));
                    }
                    for (int k = 0; k < EN_ARMY_COUNT; ++k)
                    {
                        const int tx = mirrored ? (6 + k) : (W31 - 7 - k);
                        inp.enemies.push_back(ProductionEnemyUnit{
                            .tile = {tx, ROW31}, .gridId = 0, .replacementCost = COST_HVY,
                            .hp = UNIFIED_PROD_FULL_HP, .movementPoints = MP_TANK31,
                            .minRange = 1, .maxRange = 1, .canMoveAndFire = true,
                            .perTurnThreat = COST_HVY / 4, .unitType = UNIT_TYPE_GROUND31});
                    }
                    inp.totalEnemyCombatCapital = COST_HVY * EN_ARMY_COUNT;
                    UnifiedProductionModel mdl(inp);
                    const std::array<TilePoint, 1> openAir{TilePoint{ownX, ROW31}};
                    const ProductionPlan plan = mdl.planBuilds(openAir, BUDGET_31);
                    return plan.orders.empty() ? 0 : plan.orders.front().combatGain;
                };

                const MilliFunds noAirportGain = evalStealthGain(false, 0, INC_BROKE, false);
                const MilliFunds brokeAirportGain = evalStealthGain(true, 0, INC_BROKE, false);
                const MilliFunds savingAirportGain = evalStealthGain(true, INC_SAVING, INC_SAVING, false);
                const MilliFunds richAirportGain = evalStealthGain(true, COST_FTR, INC_RICH, false);
                const MilliFunds richAirportMirror = evalStealthGain(true, COST_FTR, INC_RICH, true);
                expect(noAirportGain > 0 && brokeAirportGain == noAirportGain &&
                           savingAirportGain < noAirportGain &&
                           richAirportGain < noAirportGain && richAirportGain == richAirportMirror,
                       "v5.14(HP1-b2) Law 31: first STEALTHBOMBER prices affordable enemy Airport FIGHTER counter despite large enemy ground army (1:1 mirror)");
            }

            // Law 32 (HP1-b3): runOffMainThreadWithUiPump runs inline when headless/unregistered, offloads and pumps Qt events when UI main thread is active, supports runOnUiMainThreadSync without deadlock, inherits thread override, guards nested reentry, and propagates exceptions.
            {
                static constexpr int PUMP_SLEEP_MS = 45;
                static constexpr int TEST_THREAD_OVERRIDE = 3;
                static constexpr int SYNC_RESULT_VAL = 42;
                const auto mainTid = std::this_thread::get_id();
                std::thread::id inlineTid{};
                Coordinator::runOffMainThreadWithUiPump([&]() { inlineTid = std::this_thread::get_id(); });
                bool inlineCaught = false;
                try
                {
                    Coordinator::runOffMainThreadWithUiPump([]() { throw std::runtime_error("inline_exc"); });
                }
                catch (const std::runtime_error &)
                {
                    inlineCaught = true;
                }
                int argc = 1;
                char arg0[] = "test";
                char * argv[] = {arg0, nullptr};
                std::optional<QCoreApplication> localApp;
                if (QCoreApplication::instance() == nullptr)
                    localApp.emplace(argc, argv);
                QThread * const prevUi = Coordinator::uiMainThread().exchange(QThread::currentThread(), std::memory_order_relaxed);
                const auto restoreUi = qScopeGuard([&]() {
                    Coordinator::uiMainThread().store(prevUi, std::memory_order_relaxed);
                });
                bool timerFiredOnMain = false;
                QTimer::singleShot(0, QCoreApplication::instance(), [&]() {
                    timerFiredOnMain = (std::this_thread::get_id() == mainTid);
                });
                std::thread::id offTid{};
                std::thread::id nestedTid{};
                std::thread::id syncTid{};
                int syncVal = 0;
                int workerThreads = 0;
                {
                    Coordinator::ScopedUnifiedThreadOverride thrOverride(TEST_THREAD_OVERRIDE);
                    Coordinator::runOffMainThreadWithUiPump([&]() {
                        offTid = std::this_thread::get_id();
                        workerThreads = Coordinator::resolvedUnifiedThreadCount();
                        Coordinator::runOffMainThreadWithUiPump([&]() { nestedTid = std::this_thread::get_id(); });
                        Coordinator::runOnUiMainThreadSync([&]() {
                            syncTid = std::this_thread::get_id();
                            syncVal = SYNC_RESULT_VAL;
                        });
                        std::this_thread::sleep_for(std::chrono::milliseconds(PUMP_SLEEP_MS));
                    });
                }
                bool offCaught = false;
                try
                {
                    Coordinator::runOffMainThreadWithUiPump([]() { throw std::runtime_error("off_exc"); });
                }
                catch (const std::runtime_error &)
                {
                    offCaught = true;
                }
                expect(inlineTid == mainTid && inlineCaught && offTid != mainTid &&
                           nestedTid == offTid && syncTid == mainTid && syncVal == SYNC_RESULT_VAL &&
                           workerThreads == TEST_THREAD_OVERRIDE && timerFiredOnMain && offCaught,
                       "v5.14(HP1-b3) Law 32: runOffMainThreadWithUiPump offloads off UI main thread, pumps Qt events, marshals runOnUiMainThreadSync to UI thread, inherits thread override, prevents nested re-spawn, and propagates exceptions");
            }

            // Law 33 (Commit 5K-f): (a) ACTION_UNLOAD obeys multi-defender guard, (b) open factory spawns guard drops 1:1 mirrored,
            // (c) healthy 10-HP unit on zero-factory map has zero backward own-HQ pull.
            {
                static constexpr int W33 = 10, H33 = 3, HORIZON_33 = 8;
                static constexpr qint32 ID_TR33 = 9311, ID_INF33 = 9312, ID_D1 = 9313, ID_D2 = 9314;
                static constexpr double WEAK_DEF_DMG = 35.0;
                const auto evalUnloadHq = [&](bool includeTwoWeakDefs) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W33; loc->height = H33;
                    loc->grids = {makeGrid(W33, H33, [](int, int) { return 1; })};
                    auto pTr = makePawn(ID_TR33, {5, 1}, MP_TANK, COST_TANK, false, false, 0, 0);
                    pTr.hasNativeWeapon = false; pTr.transportCapacity = true;
                    pTr.loadingPlace = 1; pTr.loadedUnitCount = 1; pTr.loadedCargoKis = {1}; pTr.loadedCargoCost = COST_INF;
                    auto pInf = makePawn(ID_INF33, {5, 1}, MP_INF, COST_INF, false, false, 0, 0);
                    pInf.present = false; pInf.capper = true; pInf.carrierKnowledgeIndex = 0; pInf.cargoSlotIndex = 0;
                    loc->units = {pTr, pInf};
                    KnownUnit kTr = makeKnown({5, 1}, 0, MP_TANK, 0, 0, false, false, false);
                    KnownUnit kInf = makeKnown({5, 1}, 0, MP_INF, 1, 1, false, true, false);
                    kInf.canCapture = true; kInf.captureRate = CAP_FULL; kInf.carrier = 0;
                    std::vector<KnownUnit> ks{kTr, kInf};
                    std::vector<KnownUnitLink> links{{ID_TR33, {5, 1}}, {NO_UNIT, INVALID_TILE}};
                    if (includeTwoWeakDefs)
                    {
                        loc->units.push_back(makePawn(ID_D1, {8, 0}, MP_TANK, COST_TANK, true, false, 0, 0));
                        loc->units.push_back(makePawn(ID_D2, {8, 2}, MP_TANK, COST_TANK, true, false, 0, 0));
                        ks.push_back(makeKnown({8, 0}, 1, MP_TANK, 1, 1, true, true, false));
                        ks.push_back(makeKnown({8, 2}, 1, MP_TANK, 1, 1, true, true, false));
                        links.push_back({ID_D1, {8, 0}});
                        links.push_back({ID_D2, {8, 2}});
                    }
                    loc->weapon = [&](int a, int d, int dist) -> double {
                        if (!includeTwoWeakDefs || dist != 1)
                            return 0.0;
                        return ((a == 2 || a == 3) && d == 1) ? WEAK_DEF_DMG : 0.0;
                    };
                    const auto know = BattlefieldKnowledge::forTest(W33, H33, ks);
                    const std::vector<PropertyFacts> props{
                        makeProp(0, 1, 0, false, ObjectiveKind::Headquarters),
                        makeProp(8, 1, 1, false, ObjectiveKind::Headquarters),
                        makeProp(9, 1, 1, false),
                    };
                    CandidateBundle cWait = makePosCand(0, {5, 1}, {5, 1}, COST_TANK);
                    CandidateBundle cUnload = makePosCand(0, {5, 1}, {6, 1}, COST_TANK);
                    ServiceFacts uSf;
                    uSf.serviceKind = ServiceActionKind::Unload;
                    uSf.cargoSlot = 0;
                    uSf.cargoKnowledgeIndex = 1;
                    uSf.partnerUnitId = NO_UNIT;
                    uSf.unloadTile = {7, 1};
                    cUnload.bundle.components.push_back(serviceComponent(uSf));
                    const auto built = buildProb(9310 + (includeTwoWeakDefs ? 1 : 0), links,
                                                 {{0, ID_TR33, {cWait, cUnload}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W33, H33, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, makeEmptyField(W33), props, *loc, board, 1, work,
                                            neutralHqFn(), zeroSlotsFn());
                    const UnifiedTeamScore sc = ev.evaluate(std::array<int, 1>{1});
                    return sc.valid ? sc.transportValue : -1;
                };
                const MilliFunds vOpenUnload = evalUnloadHq(false);
                const MilliFunds vMultiDefUnload = evalUnloadHq(true);
                const std::string l33aMsg = "v5.14(5K-f) Law 33a: ACTION_UNLOAD obeys cumulative multi-defender guard [open=" +
                    std::to_string(vOpenUnload) + " multiDef=" + std::to_string(vMultiDefUnload) + "]";
                expect(vOpenUnload > 0 && vMultiDefUnload <= 0, l33aMsg.c_str());

                const auto evalFactoryDropGuard = [&](bool withFunds, bool swapSides) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W33; loc->height = H33;
                    loc->grids = {makeGrid(W33, H33, [](int, int) { return 1; })};
                    const auto mx = [&](int x) { return swapSides ? (W33 - 1 - x) : x; };
                    const bool sideEnemy = swapSides;
                    const TilePoint trPos{mx(3), 1}, hqPos{mx(8), 1}, facPos{mx(8), 0};
                    auto pTr = makePawn(ID_TR33, trPos, MP_TANK, COST_TANK, sideEnemy, false, 0, 0);
                    pTr.hasNativeWeapon = false; pTr.transportCapacity = true;
                    pTr.loadingPlace = 1; pTr.loadedUnitCount = 1; pTr.loadedCargoKis = {1}; pTr.loadedCargoCost = COST_INF;
                    auto pInf = makePawn(ID_INF33, trPos, MP_INF, COST_INF, sideEnemy, false, 0, 0);
                    pInf.present = false; pInf.capper = true; pInf.carrierKnowledgeIndex = 0; pInf.cargoSlotIndex = 0;
                    loc->units = {pTr, pInf};
                    KnownUnit kTr = makeKnown(trPos, swapSides ? 1 : 0, MP_TANK, 0, 0, false, false, false);
                    KnownUnit kInf = makeKnown(trPos, swapSides ? 1 : 0, MP_INF, 1, 1, false, true, false);
                    kInf.unitId = QStringLiteral("INFANTRY");
                    kInf.canCapture = true; kInf.captureRate = CAP_FULL; kInf.carrier = 0;
                    std::vector<KnownUnit> ks{kTr, kInf};
                    std::vector<KnownUnitLink> links{{ID_TR33, trPos}, {NO_UNIT, INVALID_TILE}};
                    std::vector<AssignmentActor> actors;
                    std::vector<std::int32_t> sRows;
                    const TilePoint dummyPos{mx(9), 2};
                    loc->units.push_back(makePawn(ID_D1, dummyPos, MP_INF, COST_INF, !sideEnemy, false, 0, 0));
                    ks.push_back(makeKnown(dummyPos, swapSides ? 0 : 1, MP_INF, 0, 0, false, false, false));
                    links.push_back({ID_D1, dummyPos});
                    if (!swapSides)
                    {
                        actors.push_back({0, ID_TR33, {makePosCand(0, trPos, trPos, COST_TANK)}});
                        sRows.push_back(NO_STOCK_ROW);
                    }
                    else
                    {
                        actors.push_back({2, ID_D1, {makePosCand(2, dummyPos, dummyPos, COST_INF)}});
                        sRows.push_back(NO_STOCK_ROW);
                    }
                    const auto know = BattlefieldKnowledge::forTest(W33, H33, ks);
                    const std::vector<PropertyFacts> props{
                        makeProp(mx(0), 1, swapSides ? 1 : 0, false, ObjectiveKind::Headquarters),
                        makeProp(hqPos.x, hqPos.y, swapSides ? 0 : 1, false, ObjectiveKind::Headquarters),
                        makeProp(facPos.x, facPos.y, swapSides ? 0 : 1, true),
                    };
                    ProductionModelInput pin;
                    pin.width = W33; pin.height = H33; pin.horizonTurns = HORIZON_33;
                    pin.planWorkBudget = TEST_WORK;
                    pin.grids = loc->grids;
                    ProductionUnitTemplate infT = makeAvTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF, 1, 1, -1, true, true, {55.0, 5.0});
                    infT.gridId = 0; infT.captureRate = CAP_FULL;
                    ProductionUnitTemplate tankT = makeAvTmpl(QStringLiteral("LIGHT_TANK"), COST_TANK, MP_TANK, 1, 1, -1, false, true, {95.0, 55.0});
                    tankT.gridId = 0;
                    pin.templates = {infT, tankT};
                    const MilliFunds defFunds = withFunds ? COST_TANK : 0;
                    pin.currentFunds = swapSides ? defFunds : 0;
                    pin.nextTurnIncome = 0;
                    UnifiedProductionSite facSpec;
                    facSpec.tile = facPos;
                    facSpec.owner = swapSides ? OwnerSign::Ours : OwnerSign::Enemy;
                    facSpec.buildingId = QStringLiteral("FACTORY");
                    facSpec.buildableTemplateIndices = {0, 1};
                    facSpec.ownerAvailableFunds = defFunds;
                    facSpec.ownerLiquidFunds = defFunds;
                    facSpec.ownerIncome = 0;
                    if (!swapSides)
                        facSpec.ownerDawnFinance = ProductionDawnFinance{defFunds, 0, 0, 0, 1};
                    pin.sites = {facSpec};
                    const UnifiedProductionModel prodMdl(pin);
                    const auto built = buildProb(9314 + (withFunds ? 1 : 0) + (swapSides ? 2 : 0), links, std::move(actors), sRows);
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W33, H33, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, makeEmptyField(W33), props, *loc, board, 1, work,
                                            neutralHqFn(), zeroSlotsFn(), &prodMdl);
                    const std::vector<int> ch(built.problem->actors().size(), 0);
                    return ev.evaluate(ch).transportValue;
                };
                const MilliFunds vFacNoFunds = evalFactoryDropGuard(false, false);
                const MilliFunds vFacFunded = evalFactoryDropGuard(true, false);
                const MilliFunds vFacNoFundsSwap = evalFactoryDropGuard(false, true);
                const MilliFunds vFacFundedSwap = evalFactoryDropGuard(true, true);
                const std::string l33bMsg = "v5.14(5K-f) Law 33b: open factory spawn guards transport HQ drop 1:1 mirrored [open=" +
                    std::to_string(vFacNoFunds) + " funded=" + std::to_string(vFacFunded) +
                    " openSwap=" + std::to_string(vFacNoFundsSwap) + " fundedSwap=" + std::to_string(vFacFundedSwap) + "]";
                expect(vFacNoFunds > 0 && vFacFunded == 0 && vFacNoFunds + vFacNoFundsSwap == 0 && vFacFundedSwap == 0, l33bMsg.c_str());

                // (c) Healthy 10-HP unit on zero-factory map has zero backward own-HQ pull.
                {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W33; loc->height = H33;
                    loc->grids = {makeGrid(W33, H33, [](int, int) { return 1; })};
                    auto pTank = makePawn(ID_TR33, {5, 1}, MP_TANK, COST_HTANK, false, false, 0, 0);
                    pTank.ammoByWeapon = {5}; pTank.maxAmmoByWeapon = {5};
                    auto pEnemy = makePawn(ID_D1, {9, 1}, MP_INF, COST_INF, true, false, 0, 0);
                    loc->units = {pTank, pEnemy};
                    const auto know = BattlefieldKnowledge::forTest(W33, H33, {
                        makeKnown({5, 1}, 0, MP_TANK, 1, 1, true, true, false),
                        makeKnown({9, 1}, 1, MP_INF, 0, 0, false, false, false),
                    });
                    const std::vector<PropertyFacts> props{
                        makeProp(0, 1, 0, false, ObjectiveKind::Headquarters),
                        makeProp(9, 0, 1, false, ObjectiveKind::Headquarters),
                    };
                    CandidateBundle cBack = makePosCand(0, {5, 1}, {1, 1}, COST_HTANK);
                    CandidateBundle cStay = makePosCand(0, {5, 1}, {5, 1}, COST_HTANK);
                    const auto built = buildProb(9319, {{ID_TR33, {5, 1}}, {ID_D1, {9, 1}}},
                                                 {{0, ID_TR33, {cBack, cStay}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W33, H33, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, makeEmptyField(W33), props, *loc, board, 1, work,
                                            neutralHqFn(), zeroSlotsFn());
                    const UnifiedTeamScore sBack = ev.evaluate(std::array<int, 1>{0});
                    const UnifiedTeamScore sStay = ev.evaluate(std::array<int, 1>{1});
                    const std::string l33cMsg = "v5.14(5K-f) Law 33c: healthy 10-HP unit on zero-factory map has zero backward own-HQ pull [back=" +
                        std::to_string(sBack.worstEconomicValue) + " stay=" + std::to_string(sStay.worstEconomicValue) + "]";
                    expect(sBack.valid && sStay.valid && sBack.worstEconomicValue == sStay.worstEconomicValue, l33cMsg.c_str());
                }
            }

            // Law 34 (v5.14 HP1-a2): forward-ring indirect safeEnd, stationary-indirect pullback cover, and Pass-2 symmetry.
            {
                static constexpr int W34 = 16, H34 = 5, RKT_MIN = 3, RKT_MAX = 5, MP_RKT = 5, MP_MGT = 4;
                static constexpr MilliFunds COST_RKT = 15'000'000, COST_MGT = 28'000'000;
                static constexpr double RKT_VS_MGT = 40.0, MGT_VS_RKT = 120.0, TANK_VS_TANK_34 = 55.0;
                static constexpr qint32 ID_A = 9401, ID_B = 9402, ID_C = 9403, ID_D = 9404;

                // (a) Moving back-corner Rocket facing a lethal forward defender must lose phantom safeEnd clones vs unarmed target.
                auto evalBackCornerRocket = [&](bool enemyLethal) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W34; loc->height = H34;
                    loc->grids = {makeGrid(W34, H34, [](int, int) { return 1; })};
                    auto pRkt = makePawn(ID_A, {14, 2}, MP_RKT, COST_RKT, false, false, 0, 0);
                    pRkt.availableShots = 6;
                    auto pEn = makePawn(ID_B, {2, 2}, MP_MGT, COST_MGT, true, false, 0, 0);
                    loc->units = {pRkt, pEn};
                    loc->weapon = [enemyLethal](int a, int d, int dist) -> double {
                        if (a == 0 && d == 1 && dist >= RKT_MIN && dist <= RKT_MAX)
                            return RKT_VS_MGT;
                        if (enemyLethal && a == 1 && d == 0 && dist == 1)
                            return MGT_VS_RKT;
                        return 0.0;
                    };
                    const auto know = BattlefieldKnowledge::forTest(W34, H34, {
                        makeKnown({14, 2}, 0, MP_RKT, RKT_MIN, RKT_MAX, true, false, false),
                        makeKnown({2, 2}, 1, MP_MGT, 1, 1, enemyLethal, enemyLethal, false),
                    });
                    CandidateBundle cRkt = makePosCand(0, {14, 2}, {14, 2}, COST_RKT);
                    const auto built = buildProb(9401 + (enemyLethal ? 1U : 0U),
                                                 {{ID_A, {14, 2}}, {ID_B, {2, 2}}},
                                                 {{0, ID_A, {cRkt}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W34, H34, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, makeEmptyField(W34), {}, *loc, board, 1, work,
                                            neutralHqFn(), zeroSlotsFn());
                    return ev.evaluate(std::array<int, 1>{0}).forwardCoverage;
                };
                const MilliFunds covLethalFwd = evalBackCornerRocket(true);
                const MilliFunds covUnarmedFwd = evalBackCornerRocket(false);
                const std::string l34aMsg = "v5.14(HP1-a2) Law 34a: moving back-corner Rocket clamps safeEnd against lethal forward defender [lethal=" +
                    std::to_string(covLethalFwd) + " unarmed=" + std::to_string(covUnarmedFwd) + "]";
                expect(covUnarmedFwd > covLethalFwd && covLethalFwd < 0, l34aMsg.c_str());

                // (b) Stationary-indirect cover checks att.pos (not fallback tile q) and preserves exact 1:1 mirror parity.
                auto evalIndPullback = [&](bool coverNearAttPos, bool swapSides) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W34; loc->height = H34;
                    loc->grids = {makeGrid(W34, H34, [](int, int) { return 1; })};
                    const TilePoint rktPos{1, 2};
                    const TilePoint tgtPos{6, 2};
                    const TilePoint covPos = coverNearAttPos ? TilePoint{3, 2} : TilePoint{12, 2};
                    auto pRkt = makePawn(ID_A, rktPos, 0, COST_RKT, swapSides, false, 0, 0);
                    pRkt.availableShots = 6;
                    auto pTgt = makePawn(ID_B, tgtPos, 0, COST_TANK, !swapSides, false, 0, 0);
                    auto pCov = makePawn(ID_C, covPos, MP_TANK, COST_TANK, !swapSides, false, 0, 0);
                    loc->units = {pRkt, pTgt, pCov};
                    loc->weapon = [](int a, int d, int dist) -> double {
                        if (a == 0 && d == 1 && dist >= RKT_MIN && dist <= RKT_MAX)
                            return RKT_VS_MGT;
                        if (a == 2 && d == 0 && dist == 1)
                            return MGT_VS_RKT;
                        return 0.0;
                    };
                    const int attOwner = swapSides ? 1 : 0;
                    const int defOwner = swapSides ? 0 : 1;
                    const auto know = BattlefieldKnowledge::forTest(W34, H34, {
                        makeKnown(rktPos, attOwner, 0, RKT_MIN, RKT_MAX, true, false, false),
                        makeKnown(tgtPos, defOwner, 0, 1, 1, false, false, false),
                        makeKnown(covPos, defOwner, MP_TANK, 1, 1, true, true, false),
                    });
                    std::vector<AssignmentActor> actors;
                    std::vector<std::int32_t> sRows;
                    if (!swapSides)
                    {
                        actors.push_back({0, ID_A, {makePosCand(0, rktPos, rktPos, COST_RKT)}});
                        sRows.push_back(NO_STOCK_ROW);
                    }
                    else
                    {
                        actors.push_back({1, ID_B, {makePosCand(1, tgtPos, tgtPos, COST_TANK)}});
                        actors.push_back({2, ID_C, {makePosCand(2, covPos, covPos, COST_TANK)}});
                        sRows.push_back(NO_STOCK_ROW);
                        sRows.push_back(NO_STOCK_ROW);
                    }
                    const std::uint64_t sid = 9420 + (coverNearAttPos ? 1U : 0U) + (swapSides ? 2U : 0U);
                    const auto built = buildProb(sid, {{ID_A, rktPos}, {ID_B, tgtPos}, {ID_C, covPos}}, std::move(actors), sRows);
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W34, H34, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, makeEmptyField(W34), {}, *loc, board, 1, work,
                                            neutralHqFn(), zeroSlotsFn());
                    const std::vector<int> ch(built.problem->actors().size(), 0);
                    return ev.evaluate(ch).forwardCoverage;
                };
                const MilliFunds indUncovered = evalIndPullback(false, false);
                const MilliFunds indCovered = evalIndPullback(true, false);
                const MilliFunds indUncoveredSwap = evalIndPullback(false, true);
                const MilliFunds indCoveredSwap = evalIndPullback(true, true);
                const std::string l34bMsg = "v5.14(HP1-a2) Law 34b: stationary-indirect cover requires reaching att.pos with 1:1 mirror [uncov=" +
                    std::to_string(indUncovered) + " cov=" + std::to_string(indCovered) +
                    " uncovSwap=" + std::to_string(indUncoveredSwap) + " covSwap=" + std::to_string(indCoveredSwap) + "]";
                expect(indUncovered > indCovered && indUncovered + indUncoveredSwap == 0 && indCovered + indCoveredSwap == 0,
                       l34bMsg.c_str());

                // (c) Symmetric Pass-2 (ft >= 2) mobile formations stay exact 0 with zero speculative pre-strike asymmetry.
                auto evalSymPass2 = [&](TilePoint f1Pos) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W34; loc->height = H34;
                    loc->grids = {makeGrid(W34, H34, [](int, int) { return 1; })};
                    loc->units = {
                        makePawn(ID_A, f1Pos, MP_TANK, COST_TANK, false, false, 0, 0),
                        makePawn(ID_B, {1, 2}, MP_MGT, COST_MGT, false, false, 0, 0),
                        makePawn(ID_C, {14, 2}, MP_MGT, COST_MGT, true, false, 0, 0),
                        makePawn(ID_D, {15 - f1Pos.x, 2}, MP_TANK, COST_TANK, true, false, 0, 0),
                    };
                    loc->weapon = [&](int a, int d, int dist) -> double {
                        if (dist != 1 || loc->units[static_cast<std::size_t>(a)].enemy == loc->units[static_cast<std::size_t>(d)].enemy)
                            return 0.0;
                        return TANK_VS_TANK_34;
                    };
                    const auto know = BattlefieldKnowledge::forTest(W34, H34, {
                        makeKnown(f1Pos, 0, MP_TANK, 1, 1, true, true, false),
                        makeKnown({1, 2}, 0, MP_MGT, 1, 1, true, true, false),
                        makeKnown({14, 2}, 1, MP_MGT, 1, 1, true, true, false),
                        makeKnown({15 - f1Pos.x, 2}, 1, MP_TANK, 1, 1, true, true, false),
                    });
                    const auto built = buildProb(9430 + static_cast<std::uint64_t>(f1Pos.x),
                                                 {{ID_A, f1Pos}, {ID_B, {1, 2}}, {ID_C, {14, 2}}, {ID_D, {15 - f1Pos.x, 2}}},
                                                 {{0, ID_A, {makePosCand(0, f1Pos, f1Pos, COST_TANK)}},
                                                  {1, ID_B, {makePosCand(1, {1, 2}, {1, 2}, COST_MGT)}}},
                                                 {NO_STOCK_ROW, NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W34, H34, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, makeEmptyField(W34), {}, *loc, board, 1, work,
                                            neutralHqFn(), zeroSlotsFn());
                    return ev.evaluate(std::array<int, 2>{0, 0}).forwardCoverage;
                };
                const MilliFunds symClose = evalSymPass2({3, 2});
                const MilliFunds symFar = evalSymPass2({2, 2});
                const std::string l34cMsg = "v5.14(HP1-a2) Law 34c: mirrored Pass-2 mobile formations evaluate to exact 0 [close=" +
                    std::to_string(symClose) + " far=" + std::to_string(symFar) + "]";
                expect(symClose == 0 && symFar == 0, l34cMsg.c_str());
            }

            // Law 35 (v5.14 HP1-b1a): mirrored enemy production input emits each site once with valid defenseStars.
            {
                constexpr int LAW35_W = 10;
                constexpr int LAW35_H = 10;
                constexpr int LAW35_H_TURNS = 6;
                constexpr int LAW35_FAC_DEF = 3;
                constexpr int LAW35_OWN_COUNT = 3;
                constexpr int LAW35_ENEMY_COUNT = 3;
                constexpr int LAW35_NEUTRAL_COUNT = 2;
                constexpr int LAW35_TOTAL_SITES = LAW35_OWN_COUNT + LAW35_ENEMY_COUNT + LAW35_NEUTRAL_COUNT;
                constexpr MilliFunds LAW35_INF_COST = 1'000'000;
                constexpr MilliFunds LAW35_FUNDS = 7'000'000;
                constexpr MilliFunds LAW35_INC = 5'000'000;
                constexpr int LAW35_INF_MOVE = 3;
                constexpr int LAW35_CAP_RATE = 10;

                ProductionModelInput src;
                src.width = LAW35_W;
                src.height = LAW35_H;
                src.horizonTurns = LAW35_H_TURNS;
                src.currentFunds = LAW35_FUNDS;
                src.nextTurnIncome = LAW35_INC;
                src.computeOwnSiteSurpluses = false;
                src.computeEnemySiteSurpluses = false;
                src.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                MobilityCostGrid flat(LAW35_W, LAW35_H);
                for (int y = 0; y < LAW35_H; ++y)
                    for (int x = 0; x < LAW35_W; ++x)
                        flat.setTileCost(x, y, 1);
                src.grids.push_back(flat);

                ProductionUnitTemplate inf;
                inf.unitId = QStringLiteral("INFANTRY");
                inf.cost = LAW35_INF_COST;
                inf.movementPoints = LAW35_INF_MOVE;
                inf.canCapture = true;
                inf.captureRate = LAW35_CAP_RATE;
                inf.hasWeapons = true;
                inf.gridId = 0;
                src.templates = {inf};

                for (int i = 0; i < LAW35_OWN_COUNT; ++i)
                {
                    src.sites.push_back(UnifiedProductionSite{
                        .tile = {i * 2, 0},
                        .owner = OwnerSign::Ours,
                        .buildingId = QStringLiteral("FACTORY"),
                        .buildableTemplateIndices = {0},
                        .defenseStars = LAW35_FAC_DEF});
                }
                for (int i = 0; i < LAW35_ENEMY_COUNT; ++i)
                {
                    src.sites.push_back(UnifiedProductionSite{
                        .tile = {i * 2, LAW35_H - 1},
                        .owner = OwnerSign::Enemy,
                        .buildingId = QStringLiteral("FACTORY"),
                        .buildableTemplateIndices = {0},
                        .ownerAvailableFunds = LAW35_FUNDS,
                        .ownerLiquidFunds = LAW35_FUNDS + LAW35_INC,
                        .ownerIncome = LAW35_INC,
                        .ownerNetPerTurnIncome = LAW35_INC,
                        .defenseStars = LAW35_FAC_DEF});
                }
                for (int i = 0; i < LAW35_NEUTRAL_COUNT; ++i)
                {
                    src.sites.push_back(UnifiedProductionSite{
                        .tile = {1 + i * 2, LAW35_H / 2},
                        .owner = OwnerSign::Neutral,
                        .buildingId = QStringLiteral("FACTORY"),
                        .buildableTemplateIndices = {0},
                        .defenseStars = LAW35_FAC_DEF});
                }

                const ProductionModelInput mirror =
                    UnifiedProductionInternalAccess::buildMirroredEnemyInput(src, nullptr);
                std::set<std::pair<int, int>> uniqueTiles;
                int mirroredOurs = 0;
                int mirroredEnemies = 0;
                bool allDefenseValid = true;
                bool allMirroredEnemyFunded = true;
                for (const auto & s : mirror.sites)
                {
                    uniqueTiles.emplace(s.tile.x, s.tile.y);
                    if (s.defenseStars != LAW35_FAC_DEF)
                        allDefenseValid = false;
                    if (s.owner == OwnerSign::Ours)
                        ++mirroredOurs;
                    else if (s.owner == OwnerSign::Enemy)
                    {
                        ++mirroredEnemies;
                        if (!s.ownerDawnFinance.has_value() ||
                            s.ownerDawnFinance->openingFunds != LAW35_FUNDS ||
                            s.ownerDawnFinance->income != LAW35_INC)
                        {
                            allMirroredEnemyFunded = false;
                        }
                    }
                }
                UnifiedProductionModel mirrorModel(mirror);
                const std::array<TilePoint, LAW35_ENEMY_COUNT> mirrorOpen{
                    TilePoint{0, LAW35_H - 1}, TilePoint{2, LAW35_H - 1}, TilePoint{4, LAW35_H - 1}};
                const ProductionPlan mirrorPlan = mirrorModel.planBuilds(mirrorOpen, mirror.currentFunds);
                expect(static_cast<int>(mirror.sites.size()) == LAW35_TOTAL_SITES &&
                           static_cast<int>(uniqueTiles.size()) == LAW35_TOTAL_SITES &&
                           mirroredOurs == LAW35_ENEMY_COUNT && mirroredEnemies == LAW35_OWN_COUNT &&
                           allDefenseValid && allMirroredEnemyFunded && mirrorModel.valid() &&
                           !mirrorPlan.budgetExhausted,
                       "v5.14(HP1-b1a) Law 35: mirrored enemy production input emits each site once with zero duplicates and valid defenseStars");
            }

            // Law 36 (v5.14 HP1-d1): static wingman partition + 1-tile-behind indirect cover, 1-shot-per-shooter + N-defender cover,
            // surviving F1 direct-fire Pass-2 continuation, and zero sameTileAsTr transport HQ teleportation.
            {
                static constexpr int W36 = 16, H36 = 5, ROW36 = 2;
                static constexpr int MP_MECH36 = 2, MP_APC36 = 6;
                static constexpr MilliFunds COST_APC36 = 5'000'000;
                static constexpr double KILL_DMG36 = 120.0, HALF_DMG36 = 50.0, CHIP_DMG36 = 20.0;
                static constexpr qint32 ID36_A = 9601, ID36_B = 9602, ID36_C = 9603, ID36_D = 9604;

                // Law 36a: moving fast direct vs slower target gets 1-tile-behind Artillery static wingman cover (1:1 mirrored).
                auto evalArtScreen = [&](bool withArty, bool swapSides) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W36; loc->height = H36;
                    loc->grids = {makeGrid(W36, H36, [](int, int) { return 1; })};
                    const TilePoint attPos{1, ROW36};
                    const TilePoint tgtPos{9, ROW36};
                    const TilePoint artPos{10, ROW36};
                    auto pAtt = makePawn(ID36_A, attPos, MP_TANK, COST_TANK, swapSides, false, 0, 0);
                    auto pTgt = makePawn(ID36_B, tgtPos, MP_MECH36, COST_INF, !swapSides, false, 0, 0);
                    loc->units = {pAtt, pTgt};
                    if (withArty)
                        loc->units.push_back(makePawn(ID36_C, artPos, MP_ARTY, COST_ARTY, !swapSides, false, 0, 0));
                    loc->weapon = [withArty](int a, int d, int dist) -> double {
                        if (a == 0 && d == 1 && dist == 1)
                            return KILL_DMG36;
                        if (withArty && a == 2 && d == 0 && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R)
                            return HALF_DMG36;
                        return 0.0;
                    };
                    const int attOwner = swapSides ? 1 : 0;
                    const int defOwner = swapSides ? 0 : 1;
                    std::vector<KnownUnit> knowns{
                        makeKnown(attPos, attOwner, MP_TANK, 1, 1, true, true, false),
                        makeKnown(tgtPos, defOwner, MP_MECH36, 1, 1, false, false, false),
                    };
                    if (withArty)
                        knowns.push_back(makeKnown(artPos, defOwner, MP_ARTY, ARTY_MIN_R, ARTY_MAX_R, true, false, false));
                    const auto know = BattlefieldKnowledge::forTest(W36, H36, knowns);
                    std::vector<KnownUnitLink> links{{ID36_A, attPos}, {ID36_B, tgtPos}};
                    if (withArty)
                        links.push_back(KnownUnitLink{ID36_C, artPos});
                    std::vector<AssignmentActor> actors;
                    std::vector<std::int32_t> sRows;
                    if (!swapSides)
                    {
                        actors.push_back({0, ID36_A, {makePosCand(0, attPos, attPos, COST_TANK)}});
                        sRows.push_back(NO_STOCK_ROW);
                    }
                    else
                    {
                        actors.push_back({1, ID36_B, {makePosCand(1, tgtPos, tgtPos, COST_INF)}});
                        sRows.push_back(NO_STOCK_ROW);
                        if (withArty)
                        {
                            actors.push_back({2, ID36_C, {makePosCand(2, artPos, artPos, COST_ARTY)}});
                            sRows.push_back(NO_STOCK_ROW);
                        }
                    }
                    const std::uint64_t sid = 9600U + (withArty ? 1U : 0U) + (swapSides ? 2U : 0U);
                    const auto built = buildProb(sid, links, std::move(actors), sRows);
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W36, H36, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, makeEmptyField(W36), {}, *loc, board, 1, work,
                                            neutralHqFn(), zeroSlotsFn());
                    const std::vector<int> ch(built.problem->actors().size(), 0);
                    return ev.evaluate(ch).forwardCoverage;
                };
                const MilliFunds covNoArty = evalArtScreen(false, false);
                const MilliFunds covWithArty = evalArtScreen(true, false);
                const MilliFunds covNoArtySwap = evalArtScreen(false, true);
                const MilliFunds covWithArtySwap = evalArtScreen(true, true);
                const std::string l36aMsg = "v5.14(HP1-d1) Law 36a: 1-tile-behind Artillery screens slower frontline target with 1:1 mirror [no=" +
                    std::to_string(covNoArty) + " with=" + std::to_string(covWithArty) +
                    " noSwap=" + std::to_string(covNoArtySwap) + " withSwap=" + std::to_string(covWithArtySwap) + "]";
                expect(covNoArty > covWithArty && covNoArty + covNoArtySwap == 0 && covWithArty + covWithArtySwap == 0,
                       l36aMsg.c_str());

                // Law 36b: 1-shot-per-shooter conservation (no fractional shot splitting across 2 targets) + N-defender cover without deterred-arc drain.
                {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W36; loc->height = H36;
                    loc->grids = {makeGrid(W36, H36, [](int, int) { return 1; })};
                    const TilePoint attPos{1, ROW36};
                    const TilePoint e1Pos{11, ROW36};
                    const TilePoint e2Pos{12, ROW36};
                    loc->units = {
                        makePawn(ID36_A, attPos, MP_TANK, COST_TANK, false, false, 0, 0),
                        makePawn(ID36_B, e1Pos, 0, COST_INF, true, false, 0, 0),
                        makePawn(ID36_C, e2Pos, 0, COST_INF, true, false, 0, 0),
                    };
                    loc->weapon = [](int a, int d, int dist) -> double {
                        return (a == 0 && d >= 1 && dist == 1) ? KILL_DMG36 : 0.0;
                    };
                    const auto know = BattlefieldKnowledge::forTest(W36, H36, {
                        makeKnown(attPos, 0, MP_TANK, 1, 1, true, true, false),
                        makeKnown(e1Pos, 1, 0, 1, 1, false, false, false),
                        makeKnown(e2Pos, 1, 0, 1, 1, false, false, false),
                    });
                    const auto built = buildProb(9610U, {{ID36_A, attPos}, {ID36_B, e1Pos}, {ID36_C, e2Pos}},
                        {{0, ID36_A, {makePosCand(0, attPos, attPos, COST_TANK)}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W36, H36, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, makeEmptyField(W36), {}, *loc, board, 1, work,
                                            neutralHqFn(), zeroSlotsFn());
                    const MilliFunds covSingle = ev.evaluate(std::array<int, 1>{0}).forwardCoverage;
                    const MilliFunds oneInfCap = (COST_INF * (HORIZON_STD - 2)) / HORIZON_STD;

                    auto evalTwoCoverWithBait = [&](bool addBaitInf) -> MilliFunds {
                        static constexpr double COVER_CHIP36 = 30.0;
                        auto locC = std::make_shared<CombatTerrain>();
                        locC->width = W36; locC->height = H36;
                        locC->grids = {makeGrid(W36, H36, [](int, int) { return 1; })};
                        const TilePoint baitPos{2, ROW36};
                        const TilePoint tkPos{1, ROW36};
                        const TilePoint tgtPos{10, ROW36};
                        const TilePoint cov1Pos{11, ROW36 - 1};
                        const TilePoint cov2Pos{11, ROW36 + 1};
                        std::vector<KnownUnit> ks;
                        std::vector<KnownUnitLink> lks;
                        std::vector<AssignmentActor> acts;
                        std::vector<std::int32_t> sr;
                        int nextKi = 0;
                        int baitKi = -1;
                        if (addBaitInf)
                        {
                            constexpr qint32 ID36_BAIT = 9605;
                            baitKi = nextKi++;
                            locC->units.push_back(makePawn(ID36_BAIT, baitPos, MP_TANK, COST_TANK, false, false, 0, 0));
                            ks.push_back(makeKnown(baitPos, 0, MP_TANK, 1, 1, true, true, false));
                            lks.push_back(KnownUnitLink{ID36_BAIT, baitPos});
                            acts.push_back({baitKi, ID36_BAIT, {makePosCand(baitKi, baitPos, baitPos, COST_TANK)}});
                            sr.push_back(NO_STOCK_ROW);
                        }
                        const int tkKi = nextKi++;
                        const int tgtKi = nextKi++;
                        const int cov1Ki = nextKi++;
                        const int cov2Ki = nextKi++;
                        locC->units.push_back(makePawn(ID36_A, tkPos, MP_TANK, COST_HTANK, false, false, 0, 0));
                        locC->units.push_back(makePawn(ID36_B, tgtPos, MP_TANK, COST_TANK, true, false, 0, 0));
                        locC->units.push_back(makePawn(ID36_C, cov1Pos, 0, COST_ARTY, true, false, 0, 0));
                        locC->units.push_back(makePawn(ID36_D, cov2Pos, 0, COST_ARTY, true, false, 0, 0));
                        ks.push_back(makeKnown(tkPos, 0, MP_TANK, 1, 1, true, true, false));
                        ks.push_back(makeKnown(tgtPos, 1, MP_TANK, 1, 1, false, false, false));
                        ks.push_back(makeKnown(cov1Pos, 1, 0, ARTY_MIN_R, ARTY_MAX_R, true, false, false));
                        ks.push_back(makeKnown(cov2Pos, 1, 0, ARTY_MIN_R, ARTY_MAX_R, true, false, false));
                        lks.push_back(KnownUnitLink{ID36_A, tkPos});
                        lks.push_back(KnownUnitLink{ID36_B, tgtPos});
                        lks.push_back(KnownUnitLink{ID36_C, cov1Pos});
                        lks.push_back(KnownUnitLink{ID36_D, cov2Pos});
                        acts.push_back({tkKi, ID36_A, {makePosCand(tkKi, tkPos, tkPos, COST_HTANK)}});
                        sr.push_back(NO_STOCK_ROW);
                        locC->weapon = [baitKi, tkKi, tgtKi, cov1Ki, cov2Ki](int a, int d, int dist) -> double {
                            if (a == tkKi && d == tgtKi && dist == 1)
                                return KILL_DMG36;
                            if (baitKi >= 0 && a == baitKi && d == tgtKi && dist == 1)
                                return CHIP_DMG36;
                            if ((a == cov1Ki || a == cov2Ki) && (d == tkKi || d == baitKi) &&
                                dist >= ARTY_MIN_R && dist <= ARTY_MAX_R)
                            {
                                return COVER_CHIP36;
                            }
                            return 0.0;
                        };
                        const auto knC = BattlefieldKnowledge::forTest(W36, H36, ks);
                        const auto bltC = buildProb(9615U + (addBaitInf ? 1U : 0U), lks, std::move(acts), sr);
                        std::int64_t wkC = TEST_WORK; locC->workLeft = &wkC; const ReplyBoard bdC = mkBoard(W36, H36, locC);
                        UnifiedTeamEvaluator evC(*bltC.problem, knC, makeEmptyField(W36), {}, *locC, bdC, 1, wkC,
                                                 neutralHqFn(), zeroSlotsFn());
                        const std::vector<int> chC(bltC.problem->actors().size(), 0);
                        return evC.evaluate(chC).forwardCoverage;
                    };
                    const MilliFunds covNoBait = evalTwoCoverWithBait(false);
                    const MilliFunds covWithBait = evalTwoCoverWithBait(true);
                    const std::string l36bMsg = "v5.14(HP1-d1) Law 36b: 1-shot-per-shooter conservation and zero deterred-arc cover drain [single=" +
                        std::to_string(covSingle) + " cap=" + std::to_string(oneInfCap) +
                        " noBait=" + std::to_string(covNoBait) + " withBait=" + std::to_string(covWithBait) + "]";
                    expect(covSingle > 0 && covSingle <= oneInfCap && covNoBait == 0 && covWithBait == covNoBait, l36bMsg.c_str());
                }

                // Law 36c (#2238 Priority #1): surviving F1 direct-fire unit continues into Pass-2 on Turn 2 (1:1 mirrored).
                auto evalSurvivingF1Pass2 = [&](bool addSecondTarget, bool swapSides) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W36; loc->height = H36;
                    loc->grids = {makeGrid(W36, H36, [](int, int) { return 1; })};
                    const TilePoint htPos{1, ROW36};
                    const TilePoint e1Pos{2, ROW36};
                    const TilePoint e2Pos{7, ROW36};
                    loc->units = {
                        makePawn(ID36_A, htPos, MP_HTANK, COST_HTANK, swapSides, false, 0, 0),
                        makePawn(ID36_B, e1Pos, 0, COST_INF, !swapSides, false, 0, 0),
                    };
                    if (addSecondTarget)
                        loc->units.push_back(makePawn(ID36_C, e2Pos, 0, COST_TANK, !swapSides, false, 0, 0));
                    loc->weapon = [addSecondTarget](int a, int d, int dist) -> double {
                        if (dist != 1 || a != 0)
                            return 0.0;
                        if (d == 1 || (addSecondTarget && d == 2))
                            return KILL_DMG36;
                        return 0.0;
                    };
                    const int attOwner = swapSides ? 1 : 0;
                    const int defOwner = swapSides ? 0 : 1;
                    std::vector<KnownUnit> ks{
                        makeKnown(htPos, attOwner, MP_HTANK, 1, 1, true, true, false),
                        makeKnown(e1Pos, defOwner, 0, 1, 1, false, false, false),
                    };
                    std::vector<KnownUnitLink> lks{{ID36_A, htPos}, {ID36_B, e1Pos}};
                    if (addSecondTarget)
                    {
                        ks.push_back(makeKnown(e2Pos, defOwner, 0, 1, 1, false, false, false));
                        lks.push_back(KnownUnitLink{ID36_C, e2Pos});
                    }
                    std::vector<AssignmentActor> acts;
                    std::vector<std::int32_t> sr;
                    if (!swapSides)
                    {
                        acts.push_back({0, ID36_A, {makePosCand(0, htPos, htPos, COST_HTANK)}});
                        sr.push_back(NO_STOCK_ROW);
                    }
                    else
                    {
                        acts.push_back({1, ID36_B, {makePosCand(1, e1Pos, e1Pos, COST_INF)}});
                        sr.push_back(NO_STOCK_ROW);
                        if (addSecondTarget)
                        {
                            acts.push_back({2, ID36_C, {makePosCand(2, e2Pos, e2Pos, COST_TANK)}});
                            sr.push_back(NO_STOCK_ROW);
                        }
                    }
                    const auto kn = BattlefieldKnowledge::forTest(W36, H36, ks);
                    const std::uint64_t sid = 9620U + (addSecondTarget ? 1U : 0U) + (swapSides ? 2U : 0U);
                    const auto blt = buildProb(sid, lks, std::move(acts), sr);
                    std::int64_t wk = TEST_WORK; loc->workLeft = &wk; const ReplyBoard bd = mkBoard(W36, H36, loc);
                    UnifiedTeamEvaluator ev(*blt.problem, kn, makeEmptyField(W36), {}, *loc, bd, 1, wk,
                                            neutralHqFn(), zeroSlotsFn());
                    const std::vector<int> ch(blt.problem->actors().size(), 0);
                    return ev.evaluate(ch).forwardCoverage;
                };
                const MilliFunds covF1One = evalSurvivingF1Pass2(false, false);
                const MilliFunds covF1Two = evalSurvivingF1Pass2(true, false);
                const MilliFunds covF1TwoSwap = evalSurvivingF1Pass2(true, true);
                const std::string l36cMsg = "v5.14(HP1-d1) Law 36c: surviving F1 direct-fire unit continues into Pass-2 at readyTurn=2 with 1:1 mirror [one=" +
                    std::to_string(covF1One) + " two=" + std::to_string(covF1Two) + " swap=" + std::to_string(covF1TwoSwap) + "]";
                expect(covF1Two > covF1One && covF1Two + covF1TwoSwap == 0, l36cMsg.c_str());

                // Law 36d: unloaded passenger stepping onto transport's vacated starting tile never teleports to distant enemy HQ at tLoad=1.
                {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W36; loc->height = H36;
                    loc->grids = {makeGrid(W36, H36, [](int, int) { return 1; })};
                    const TilePoint apcStart{14, ROW36};
                    const TilePoint apcEnd{13, ROW36};
                    const TilePoint infStart{15, ROW36};
                    const TilePoint eHqPos{0, ROW36};
                    const TilePoint eGuardPos{0, ROW36 + 1};
                    auto pApc = makePawn(ID36_A, apcStart, MP_APC36, COST_APC36, false, false, 0, 0);
                    pApc.hasNativeWeapon = false;
                    pApc.transportCapacity = true;
                    pApc.loadingPlace = 1;
                    pApc.compatiblePassengerKis = {1};
                    auto pInf = makePawn(ID36_B, infStart, MP_INF, COST_INF, false, false, 0, 0);
                    pInf.capper = true;
                    auto pGuard = makePawn(ID36_C, eGuardPos, 0, COST_HTANK, true, false, 0, 0);
                    loc->units = {pApc, pInf, pGuard};
                    loc->weapon = [](int, int, int) -> double { return 0.0; };
                    auto kInf = makeKnown(infStart, 0, MP_INF, 1, 1, false, true, false);
                    kInf.canCapture = true; kInf.captureRate = CAP_FULL;
                    const auto know = BattlefieldKnowledge::forTest(W36, H36, {
                        makeKnown(apcStart, 0, MP_APC36, 1, 1, false, true, false),
                        kInf,
                        makeKnown(eGuardPos, 1, 0, 1, 1, false, false, false),
                    });
                    const std::vector<PropertyFacts> props{makeProp(eHqPos.x, eHqPos.y, 1, false, ObjectiveKind::Headquarters)};
                    CandidateBundle cApcMove = makePosCand(0, apcStart, apcEnd, COST_APC36);
                    CandidateBundle cInfStay = makePosCand(1, infStart, infStart, COST_INF);
                    CandidateBundle cInfOldApc = makePosCand(1, infStart, apcStart, COST_INF);
                    const auto built = buildProb(9630U, {{ID36_A, apcStart}, {ID36_B, infStart}, {ID36_C, eGuardPos}},
                        {{0, ID36_A, {cApcMove}}, {1, ID36_B, {cInfStay, cInfOldApc}}}, {NO_STOCK_ROW, NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W36, H36, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, makeEmptyField(W36), props, *loc, board, 1, work,
                                            neutralHqFn(), zeroSlotsFn());
                    const UnifiedTeamScore scStay = ev.evaluate(std::array<int, 2>{0, 0});
                    const UnifiedTeamScore scOldTile = ev.evaluate(std::array<int, 2>{0, 1});
                    const std::string l36dMsg = "v5.14(HP1-d1) Law 36d: stepping onto transport vacated tile yields zero phantom HQ teleport [stayTr=" +
                        std::to_string(scStay.transportValue) + " oldTileTr=" + std::to_string(scOldTile.transportValue) + "]";
                    expect(scStay.valid && scOldTile.valid && scOldTile.transportValue == scStay.transportValue &&
                           scOldTile.transportValue < COST_HTANK,
                           l36dMsg.c_str());
                }
            }

            // Law 38 (v5.15 combat-2): sea/air uniform-cost gridAttackRingTurnSteppedState, unloaded transport cargo conservation,
            // stationary indirect E1 counter-exposure + 4-slot melee matching, and causal F0 Missile splash + pure stealth damage cache.
            {
                static constexpr int W38 = 10, H38 = 5, ROW38 = 2;
                static constexpr int MP_SHIP38 = 5, SHIP_MIN_R = 2, SHIP_MAX_R = 4;
                static constexpr double KILL_DMG38 = 120.0, HALF_DMG38 = 60.0;
                static constexpr qint32 ID38_A = 9801, ID38_B = 9802, ID38_C = 9803, ID38_D = 9804;

                // Law 38a: gridAttackRingTurnSteppedState on uniform-cost Sea/Air grid (grid 1) never falls back to impassable land grid 0.
                {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W38; loc->height = H38;
                    loc->grids = {
                        makeGrid(W38, H38, [](int x, int) { return x >= 2 && x <= 7 ? IMPASSABLE_COST : 1; }),
                        makeGrid(W38, H38, [](int, int) { return 1; }),
                    };
                    const TilePoint bshipPos{1, ROW38};
                    const TilePoint tgtPos{9, ROW38};
                    auto pShip = makePawn(ID38_A, bshipPos, MP_SHIP38, COST_HTANK, false, false, 1, 1);
                    auto pTgt = makePawn(ID38_B, tgtPos, 0, COST_TANK, true, false, 0, 0);
                    loc->units = {pShip, pTgt};
                    loc->weapon = [](int a, int d, int dist) -> double {
                        return (a == 0 && d == 1 && dist >= SHIP_MIN_R && dist <= SHIP_MAX_R) ? KILL_DMG38 : 0.0;
                    };
                    const auto know = BattlefieldKnowledge::forTest(W38, H38, {
                        makeKnown(bshipPos, 0, MP_SHIP38, SHIP_MIN_R, SHIP_MAX_R, true, false, false),
                        makeKnown(tgtPos, 1, 0, 1, 1, false, false, false),
                    });
                    const auto built = buildProb(9800U, {{ID38_A, bshipPos}, {ID38_B, tgtPos}},
                        {{0, ID38_A, {makePosCand(0, bshipPos, bshipPos, COST_HTANK)}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W38, H38, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, makeEmptyField(W38), {}, *loc, board, 1, work,
                                            neutralHqFn(), zeroSlotsFn());
                    const int st = ev.gridAttackRingTurnSteppedState(1, bshipPos, tgtPos, MP_SHIP38, SHIP_MIN_R, SHIP_MAX_R);
                    const std::string msg = "v5.15(combat-2) Law 38a: uniform-cost Sea/Air gridAttackRingTurnSteppedState stays reachable [st=" +
                        std::to_string(st) + "]";
                    expect(st > 0 && st < UNIFIED_UNREACHABLE_COST, msg.c_str());
                }

                // Law 38b: F0-unloaded transport killed in E0 does not double-charge unloaded passenger's loadedCargoCost.
                {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W38; loc->height = H38;
                    loc->grids = {makeGrid(W38, H38, [](int, int) { return 1; })};
                    const TilePoint apcPos{3, ROW38};
                    const TilePoint dropTile{2, ROW38};
                    const TilePoint ePos{4, ROW38};
                    auto pApc = makePawn(ID38_A, apcPos, MP_TANK, COST_TANK, false, false, 0, 0);
                    pApc.hasNativeWeapon = false;
                    pApc.transportCapacity = true;
                    pApc.loadingPlace = 1;
                    pApc.loadedCargoKis = {1};
                    pApc.loadedCargoCost = COST_HTANK;
                    auto pCargo = makePawn(ID38_B, INVALID_TILE, MP_HTANK, COST_HTANK, false, false, 0, 0);
                    pCargo.present = false;
                    auto pEnemy = makePawn(ID38_C, ePos, MP_HTANK, COST_HTANK, true, false, 0, 0);
                    loc->units = {pApc, pCargo, pEnemy};
                    loc->weapon = [](int a, int d, int dist) -> double {
                        return (a == 2 && d == 0 && dist == 1) ? KILL_DMG38 : 0.0;
                    };
                    KnownUnit kCargo = makeKnown(apcPos, 0, MP_HTANK, 1, 1, false, true, false);
                    kCargo.carrier = 0;
                    const auto know = BattlefieldKnowledge::forTest(W38, H38, {
                        makeKnown(apcPos, 0, MP_TANK, 1, 1, false, true, false),
                        kCargo,
                        makeKnown(ePos, 1, MP_HTANK, 1, 1, true, true, false),
                    });
                    auto attachKiller = [&](CandidateBundle & c) {
                        auto tileFacts = std::make_shared<ReplyTileFacts>();
                        tileFacts->target = apcPos;
                        tileFacts->shooters.push_back(ReplyShooterFacts{
                            .slot = 0, .shooterIndex = 2, .tile = ePos, .dayStartHpSteps = UNIT_HP_STEPS,
                            .distance = 1, .live = true, .direct = true, .firingTiles = {ePos}, .cost = COST_HTANK});
                        auto rf = std::make_shared<ReplyFacts>(*c.replyFacts);
                        rf->tile = tileFacts;
                        rf->shots = {ReplyShotBase{KILL_DMG38, KILL_DMG38, NO_COUNTER}};
                        c.replyFacts = std::move(rf);
                    };
                    CandidateBundle cKeep = makePosCand(0, apcPos, apcPos, COST_TANK);
                    CandidateBundle cUnload = makePosCand(0, apcPos, apcPos, COST_TANK);
                    attachKiller(cKeep);
                    attachKiller(cUnload);
                    auto & unloadComp = cUnload.bundle.components.emplace_back();
                    unloadComp.kind = ComponentKind::Service;
                    unloadComp.service.serviceKind = ServiceActionKind::Unload;
                    unloadComp.service.cargoSlot = 0;
                    unloadComp.service.cargoKnowledgeIndex = 1;
                    unloadComp.service.unloadTile = dropTile;
                    const auto built = buildProb(9810U, {{ID38_A, apcPos}, {NO_UNIT, INVALID_TILE}, {ID38_C, ePos}},
                        {{0, ID38_A, {cKeep, cUnload}}}, {NO_STOCK_ROW});
                    expect(built.problem.has_value(), "v5.15(combat-2) Law 38b: problem build succeeds");
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W38, H38, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, makeEmptyField(W38), {}, *loc, board, 1, work,
                                            neutralHqFn(), zeroSlotsFn());
                    const UnifiedTeamScore scKeep = ev.evaluate(std::array<int, 1>{0});
                    const UnifiedTeamScore scUnload = ev.evaluate(std::array<int, 1>{1});
                    const std::string msg = "v5.15(combat-2) Law 38b: F0-unloaded transport killed in E0 spares unloaded cargo cost [keepV=" +
                        std::to_string(scKeep.valid) + " unloadV=" + std::to_string(scUnload.valid) +
                        " keepMat=" + std::to_string(scKeep.realizedMaterial) +
                        " unloadMat=" + std::to_string(scUnload.realizedMaterial) + "]";
                    expect(scKeep.valid && scUnload.valid && scUnload.realizedMaterial > scKeep.realizedMaterial &&
                           scUnload.realizedMaterial - scKeep.realizedMaterial >= COST_HTANK,
                           msg.c_str());
                }

                // Law 38c: stationary indirect F1 retaliator prices E1 counter-exposure (2nd melee attacker uses alternate open square).
                {
                    auto evalIndirectF1WithE1 = [&](int coverCount) -> MilliFunds {
                        auto loc = std::make_shared<CombatTerrain>();
                        loc->width = W38; loc->height = H38;
                        loc->grids = {makeGrid(W38, H38, [](int, int) { return 1; })};
                        const TilePoint baitPos{5, ROW38};
                        const TilePoint eShotPos{4, ROW38};
                        const TilePoint artPos{2, ROW38};
                        const TilePoint eCov1Pos{2, ROW38 - 1};
                        const TilePoint eCov2Pos{2, ROW38 + 1};
                        auto pBait = makePawn(ID38_A, baitPos, 0, COST_INF, false, false, 0, 0);
                        auto pArt = makePawn(ID38_B, artPos, 0, COST_HTANK, false, false, 0, 0);
                        auto pEShot = makePawn(ID38_C, eShotPos, MP_INF, COST_TANK, true, false, 0, 0);
                        loc->units = {pBait, pArt, pEShot};
                        std::vector<KnownUnit> ks{
                            makeKnown(baitPos, 0, 0, 1, 1, false, false, false),
                            makeKnown(artPos, 0, 0, ARTY_MIN_R, ARTY_MAX_R, true, false, false),
                            makeKnown(eShotPos, 1, MP_INF, 1, 1, true, true, false),
                        };
                        std::vector<KnownUnitLink> lks{{ID38_A, baitPos}, {ID38_B, artPos}, {ID38_C, eShotPos}};
                        if (coverCount >= 1)
                        {
                            loc->units.push_back(makePawn(ID38_D, eCov1Pos, MP_TANK, COST_TANK, true, false, 0, 0));
                            ks.push_back(makeKnown(eCov1Pos, 1, MP_TANK, 1, 1, true, true, false));
                            lks.push_back(KnownUnitLink{ID38_D, eCov1Pos});
                        }
                        if (coverCount >= 2)
                        {
                            constexpr qint32 ID38_E = 9805;
                            loc->units.push_back(makePawn(ID38_E, eCov2Pos, MP_TANK, COST_TANK, true, false, 0, 0));
                            ks.push_back(makeKnown(eCov2Pos, 1, MP_TANK, 1, 1, true, true, false));
                            lks.push_back(KnownUnitLink{ID38_E, eCov2Pos});
                        }
                        loc->weapon = [coverCount](int a, int d, int dist) -> double {
                            if (a == 2 && d == 0 && dist == 1)
                                return KILL_DMG38;
                            if (a == 1 && d == 2 && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R)
                                return KILL_DMG38;
                            if (((coverCount >= 1 && a == 3) || (coverCount >= 2 && a == 4)) && d == 1 && dist == 1)
                                return HALF_DMG38;
                            return 0.0;
                        };
                        CandidateBundle cBait = makePosCand(0, baitPos, baitPos, COST_INF);
                        auto tileFacts = std::make_shared<ReplyTileFacts>();
                        tileFacts->target = baitPos;
                        tileFacts->shooters.push_back(ReplyShooterFacts{
                            .slot = 0, .shooterIndex = 2, .tile = eShotPos, .dayStartHpSteps = UNIT_HP_STEPS,
                            .distance = 1, .live = true, .direct = true, .firingTiles = {eShotPos}, .cost = COST_TANK});
                        auto rf = std::make_shared<ReplyFacts>(*cBait.replyFacts);
                        rf->tile = tileFacts;
                        rf->shots = {ReplyShotBase{KILL_DMG38, KILL_DMG38, NO_COUNTER}};
                        cBait.replyFacts = std::move(rf);
                        const auto kn = BattlefieldKnowledge::forTest(W38, H38, ks);
                        const auto built = buildProb(9820U + static_cast<std::uint64_t>(coverCount), lks,
                            {{0, ID38_A, {cBait}},
                             {1, ID38_B, {makePosCand(1, artPos, artPos, COST_HTANK)}}},
                            {NO_STOCK_ROW, NO_STOCK_ROW});
                        std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W38, H38, loc);
                        UnifiedTeamEvaluator ev(*built.problem, kn, makeEmptyField(W38), {}, *loc, board, 1, work,
                                                neutralHqFn(), zeroSlotsFn());
                        const auto prep = prepareReplyPassPlan(*built.problem, std::array<int, 2>{0, 0}, board);
                        const auto eval = finishReplyPassPlan(prep, *built.problem, board, false);
                        return ev.testF1RetaliationResult(eval).total;
                    };
                    const MilliFunds f1NoCov = evalIndirectF1WithE1(0);
                    const MilliFunds f1OneCov = evalIndirectF1WithE1(1);
                    const MilliFunds f1TwoCov = evalIndirectF1WithE1(2);
                    const std::string msg = "v5.15(combat-2) Law 38c: stationary indirect F1 subtracts E1 exposure [noCov=" +
                        std::to_string(f1NoCov) + " oneCov=" + std::to_string(f1OneCov) +
                        " twoCov=" + std::to_string(f1TwoCov) + "]";
                    expect(f1NoCov == COST_TANK && f1OneCov == 0 && f1TwoCov == 0, msg.c_str());
                }

                // Law 38d: causal F0 Missile splash updates enemyAfterOwn + realizedMaterial, and maxWeaponBaseDamage is pure for stealthed targets.
                {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W38; loc->height = H38;
                    loc->grids = {makeGrid(W38, H38, [](int, int) { return 1; })};
                    loc->siloRules.damageSteps = 3;
                    loc->siloRules.blastRadius = 2;
                    const TilePoint infPos{1, ROW38};
                    const TilePoint artPos{4, ROW38};
                    const TilePoint spotPos{6, ROW38};
                    const TilePoint ePos{7, ROW38};
                    auto pInf = makePawn(ID38_A, infPos, MP_INF, COST_INF, false, false, 0, 0);
                    auto pEnemy = makePawn(ID38_B, ePos, 0, COST_HTANK, true, false, 0, 0);
                    pEnemy.isStealthed = true;
                    auto pArt = makePawn(ID38_C, artPos, 0, COST_ARTY, false, false, 0, 0);
                    auto pSpot = makePawn(ID38_D, spotPos, 0, COST_INF, false, false, 0, 0);
                    loc->units = {pInf, pEnemy, pArt, pSpot};
                    loc->weapon = [](int a, int d, int dist) -> double {
                        return (a == 2 && d == 1 && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R) ? HALF_DMG38 : 0.0;
                    };
                    const auto know = BattlefieldKnowledge::forTest(W38, H38, {
                        makeKnown(infPos, 0, MP_INF, 1, 1, false, true, false),
                        makeKnown(ePos, 1, 0, 1, 1, false, false, false),
                        makeKnown(artPos, 0, 0, ARTY_MIN_R, ARTY_MAX_R, true, false, false),
                        makeKnown(spotPos, 0, 0, 1, 1, false, false, false),
                    });
                    CandidateBundle cWait = makePosCand(0, infPos, infPos, COST_INF);
                    CandidateBundle cSilo = makePosCand(0, infPos, infPos, COST_INF);
                    auto & siloComp = cSilo.bundle.components.emplace_back();
                    siloComp.kind = ComponentKind::Service;
                    siloComp.service.serviceKind = ServiceActionKind::Missile;
                    siloComp.service.missileTargetTile = ePos;
                    siloComp.service.missileRadius = 2;
                    const auto built = buildProb(9830U,
                        {{ID38_A, infPos}, {ID38_B, ePos}, {ID38_C, artPos}, {ID38_D, spotPos}},
                        {{0, ID38_A, {cWait, cSilo}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W38, H38, loc);
                    UnifiedTeamEvaluator ev(*built.problem, know, makeEmptyField(W38), {}, *loc, board, 1, work,
                                            neutralHqFn(), zeroSlotsFn());
                    const auto prepSilo = prepareReplyPassPlan(*built.problem, std::array<int, 1>{1}, board);
                    const auto evalSilo = finishReplyPassPlan(prepSilo, *built.problem, board, false);
                    const auto itAfter = evalSilo.enemyAfterOwn.find(1);
                    const int hpAfterSilo = itAfter != evalSilo.enemyAfterOwn.end() ? itAfter->second : UNIT_HP_STEPS;
                    const UnifiedTeamScore scWait = ev.evaluate(std::array<int, 1>{0});
                    const UnifiedTeamScore scSilo = ev.evaluate(std::array<int, 1>{1});
                    const MilliFunds expectedSplash = (COST_HTANK * 3) / UNIT_HP_STEPS - (COST_INF * 3) / UNIT_HP_STEPS;
                    const std::string msg = "v5.15(combat-2) Law 38d: causal F0 Missile splash & spotted stealth indirect fire [hpAfter=" +
                        std::to_string(hpAfterSilo) + " waitMat=" + std::to_string(scWait.realizedMaterial) +
                        " siloMat=" + std::to_string(scSilo.realizedMaterial) + " fwd=" + std::to_string(scWait.forwardCoverage) + "]";
                    expect(scWait.valid && scSilo.valid && hpAfterSilo == 7 &&
                           scSilo.realizedMaterial - scWait.realizedMaterial == expectedSplash &&
                           scWait.forwardCoverage > 0,
                           msg.c_str());
                }
            }
            // Law 39 (v5.15 prod-1a): spatial factory deterrence, uniform projected/cross-domain counters, 10x OHKO guard fix, and Class 4 overrun holdVal.
            {
                constexpr int L39_W = 12;
                constexpr int L39_H = 5;
                constexpr int L39_HORIZON = 6;
                constexpr MilliFunds L39_BOMBER_COST = 22'000'000;
                constexpr MilliFunds L39_FLAK_COST = 8'000'000;
                constexpr MilliFunds L39_MDTANK_COST = 16'000'000;
                constexpr MilliFunds L39_COPTER_COST = 9'000'000;
                constexpr MilliFunds L39_STRAT_LOSS = 10'000'000;
                constexpr MilliFunds L39_EXPECTED_HOLD = 2'000'000;
                constexpr int L39_MP_BOMBER = 7;
                constexpr int L39_MP_FLAK = 6;
                constexpr int L39_MP_MDTANK = 5;
                constexpr double L39_DMG_TANK_VS_TANK = 55.0;
                constexpr double L39_DMG_BOMBER_VS_TANK = 105.0;
                constexpr double L39_DMG_FLAK_VS_BOMBER = 75.0;
                constexpr double L39_DMG_MD_VS_TANK = 85.0;
                constexpr double L39_DMG_TANK_VS_MD = 15.0;
                constexpr double L39_DMG_FLAK_VS_COPTER = 120.0;
                constexpr double L39_DMG_TANK_VS_INF = 75.0;
                constexpr double L39_DMG_WEAK_GUARD = 20.0;
                constexpr double L39_DMG_OHKO_GUARD = 100.0;

                // Law 39a: island-blind AA capital bypass gone; only spatially reachable AA deters enemy Airport Bomber.
                const auto buildLaw39a = [&](std::optional<TilePoint> friendlyFlakPos) {
                    ProductionModelInput inp;
                    inp.width = L39_W;
                    inp.height = L39_H;
                    inp.horizonTurns = L39_HORIZON;
                    inp.currentFunds = COST_TANK;
                    inp.nextTurnIncome = COST_TANK;
                    inp.friendlyAntiAirCapital = L39_BOMBER_COST;
                    inp.enemyAirCapital = 0;
                    inp.computeOwnSiteSurpluses = false;
                    inp.computeEnemySiteSurpluses = false;
                    inp.planWorkBudget = TEST_WORK;
                    const auto isLandA = [](int x, int) { return x <= 4 || x >= 7; };
                    inp.grids = {
                        makeGrid(L39_W, L39_H, [&](int x, int y) { return isLandA(x, y) ? 1 : IMPASSABLE_COST; }),
                        makeGrid(L39_W, L39_H, [](int, int) { return 1; }),
                    };
                    ProductionUnitTemplate tankT = makeAvTmpl(
                        QStringLiteral("LIGHT_TANK"), COST_TANK, MP_TANK, 1, 1, -1, true, false,
                        {L39_DMG_TANK_VS_TANK, 0.0, 0.0});
                    tankT.gridId = 0;
                    tankT.baseDamageVsEnemy = {L39_DMG_TANK_VS_TANK};
                    tankT.returnDamageFromEnemy = {L39_DMG_TANK_VS_TANK};
                    tankT.enemyFirstStrikeVsMe = {L39_DMG_TANK_VS_TANK};
                    tankT.counterDamageWhenStruck = {L39_DMG_TANK_VS_TANK};

                    ProductionUnitTemplate flakT = makeAvTmpl(
                        QStringLiteral("FLAK"), L39_FLAK_COST, L39_MP_FLAK, 1, 1, -1, true, false,
                        {0.0, 0.0, L39_DMG_FLAK_VS_BOMBER});
                    flakT.gridId = 0;
                    flakT.baseDamageVsEnemy = {0.0};
                    flakT.returnDamageFromEnemy = {0.0};
                    flakT.enemyFirstStrikeVsMe = {0.0};
                    flakT.counterDamageWhenStruck = {0.0};

                    ProductionUnitTemplate bomberT = makeAvTmpl(
                        QStringLiteral("BOMBER"), L39_BOMBER_COST, L39_MP_BOMBER, 1, 1, -1, true, false,
                        {L39_DMG_BOMBER_VS_TANK, L39_DMG_BOMBER_VS_TANK, 0.0});
                    bomberT.gridId = 1;
                    bomberT.unitType = static_cast<std::int32_t>(GameEnums::UnitType_Air);
                    bomberT.bypassesGroundDefense = true;
                    bomberT.baseDamageVsEnemy = {L39_DMG_BOMBER_VS_TANK};
                    bomberT.returnDamageFromEnemy = {0.0};
                    bomberT.enemyFirstStrikeVsMe = {0.0};
                    bomberT.counterDamageWhenStruck = {0.0};

                    inp.templates = {tankT, flakT, bomberT};
                    inp.sites = {
                        {.tile = {0, 2}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"),
                         .buildableTemplateIndices = {0, 1}},
                        {.tile = {4, 2}, .owner = OwnerSign::Enemy, .buildingId = QStringLiteral("AIRPORT"),
                         .buildableTemplateIndices = {2}, .ownerAvailableFunds = L39_BOMBER_COST,
                         .ownerLiquidFunds = L39_BOMBER_COST, .ownerIncome = L39_BOMBER_COST,
                         .ownerNetPerTurnIncome = L39_BOMBER_COST},
                    };
                    ProductionEnemyUnit eTank;
                    eTank.tile = {2, 2};
                    eTank.gridId = 0;
                    eTank.hp = static_cast<double>(UNIT_HP_STEPS);
                    eTank.replacementCost = COST_TANK;
                    eTank.movementPoints = MP_TANK;
                    eTank.canMoveAndFire = true;
                    eTank.directAttackSlots = 4;
                    inp.enemies = {eTank};
                    if (friendlyFlakPos.has_value())
                    {
                        inp.friendlyCombatUnits.push_back(ProductionFriendlyCombatUnit{
                            .tile = *friendlyFlakPos,
                            .gridId = 0,
                            .movementPoints = L39_MP_FLAK,
                            .minRange = 1,
                            .maxRange = 1,
                            .canMoveAndFire = true,
                            .liveCapital = L39_FLAK_COST,
                            .replacementCost = L39_FLAK_COST,
                            .templateIndex = 1});
                    }
                    return inp;
                };
                const UnifiedProductionModel mNoFlak(buildLaw39a(std::nullopt));
                const UnifiedProductionModel mFarFlak(buildLaw39a(TilePoint{10, 2}));
                const UnifiedProductionModel mNearFlak(buildLaw39a(TilePoint{1, 2}));
                const std::array<TilePoint, 1> openA{TilePoint{0, 2}};
                const ProductionPlan pNoFlak = mNoFlak.planBuilds(openA, COST_TANK);
                const ProductionPlan pFarFlak = mFarFlak.planBuilds(openA, COST_TANK);
                const ProductionPlan pNearFlak = mNearFlak.planBuilds(openA, COST_TANK);
                const std::string l39aMsg = "v5.15(prod-1a) Law 39a: island-blind AA bypass deleted, spatial AA deters Bomber [none=" +
                    std::to_string(pNoFlak.totalValue) + " far=" + std::to_string(pFarFlak.totalValue) +
                    " near=" + std::to_string(pNearFlak.totalValue) + "]";
                expect(pNoFlak.totalValue == pFarFlak.totalValue && pNearFlak.totalValue > pNoFlak.totalValue,
                       l39aMsg.c_str());

                // Law 39b: delayed/costlier projected enemy counters and projected air (with zero live air) are priced uniformly.
                const auto buildLaw39b = [&](bool withProjMd, bool testProjAir) {
                    ProductionModelInput inp;
                    inp.width = 10;
                    inp.height = L39_H;
                    inp.horizonTurns = L39_HORIZON;
                    inp.currentFunds = testProjAir ? L39_FLAK_COST : COST_TANK;
                    inp.nextTurnIncome = inp.currentFunds;
                    inp.enemyAirCapital = 0;
                    inp.computeOwnSiteSurpluses = false;
                    inp.computeEnemySiteSurpluses = false;
                    inp.planWorkBudget = TEST_WORK;
                    inp.grids = {makeGrid(10, L39_H, [](int, int) { return 1; })};
                    if (testProjAir)
                    {
                        ProductionUnitTemplate flakT = makeAvTmpl(
                            QStringLiteral("FLAK"), L39_FLAK_COST, L39_MP_FLAK, 1, 1, -1, true, false, {0.0});
                        flakT.gridId = 0;
                        flakT.baseDamageVsEnemy = {L39_DMG_FLAK_VS_COPTER};
                        flakT.returnDamageFromEnemy = {0.0};
                        flakT.enemyFirstStrikeVsMe = {0.0};
                        flakT.counterDamageWhenStruck = {L39_DMG_FLAK_VS_COPTER};
                        inp.templates = {flakT};
                        inp.sites = {{.tile = {0, 2}, .owner = OwnerSign::Ours,
                                      .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}}};
                        ProductionEnemyUnit projCopter;
                        projCopter.tile = {2, 2};
                        projCopter.gridId = 0;
                        projCopter.hp = static_cast<double>(UNIT_HP_STEPS);
                        projCopter.replacementCost = L39_COPTER_COST;
                        projCopter.movementPoints = MP_TANK;
                        projCopter.canMoveAndFire = true;
                        projCopter.bypassesGroundScreen = true;
                        projCopter.unitType = static_cast<std::int32_t>(GameEnums::UnitType_Air);
                        projCopter.directAttackSlots = 4;
                        projCopter.isProjected = true;
                        projCopter.spawnDelayTurns = 1;
                        inp.enemies = {projCopter};
                    }
                    else
                    {
                        ProductionUnitTemplate tankT = makeAvTmpl(
                            QStringLiteral("LIGHT_TANK"), COST_TANK, MP_TANK, 1, 1, -1, true, false, {L39_DMG_TANK_VS_TANK});
                        tankT.gridId = 0;
                        tankT.baseDamageVsEnemy = withProjMd ? std::vector<double>{L39_DMG_TANK_VS_INF, L39_DMG_TANK_VS_MD}
                                                             : std::vector<double>{L39_DMG_TANK_VS_INF};
                        tankT.returnDamageFromEnemy = withProjMd ? std::vector<double>{0.0, L39_DMG_MD_VS_TANK}
                                                                 : std::vector<double>{0.0};
                        tankT.enemyFirstStrikeVsMe = withProjMd ? std::vector<double>{0.0, L39_DMG_MD_VS_TANK}
                                                                : std::vector<double>{0.0};
                        tankT.counterDamageWhenStruck = withProjMd ? std::vector<double>{0.0, L39_DMG_TANK_VS_MD}
                                                                   : std::vector<double>{0.0};
                        inp.templates = {tankT};
                        inp.sites = {{.tile = {0, 2}, .owner = OwnerSign::Ours,
                                      .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}}};
                        ProductionEnemyUnit eInf;
                        eInf.tile = {2, 2};
                        eInf.gridId = 0;
                        eInf.hp = static_cast<double>(UNIT_HP_STEPS);
                        eInf.replacementCost = COST_INF;
                        eInf.movementPoints = MP_INF;
                        eInf.canMoveAndFire = true;
                        eInf.canCapture = true;
                        eInf.directAttackSlots = 4;
                        inp.enemies = {eInf};
                        if (withProjMd)
                        {
                            ProductionEnemyUnit projMd;
                            projMd.tile = {3, 2};
                            projMd.gridId = 0;
                            projMd.hp = static_cast<double>(UNIT_HP_STEPS);
                            projMd.replacementCost = L39_MDTANK_COST;
                            projMd.movementPoints = L39_MP_MDTANK;
                            projMd.canMoveAndFire = true;
                            projMd.directAttackSlots = 4;
                            projMd.isProjected = true;
                            projMd.spawnDelayTurns = 1;
                            inp.enemies.push_back(projMd);
                        }
                    }
                    return inp;
                };
                const UnifiedProductionModel mNoProjMd(buildLaw39b(false, false));
                const UnifiedProductionModel mWithProjMd(buildLaw39b(true, false));
                const UnifiedProductionModel mProjAir(buildLaw39b(false, true));
                const ProductionPlan pNoProjMd = mNoProjMd.planBuilds(openA, COST_TANK);
                const ProductionPlan pWithProjMd = mWithProjMd.planBuilds(openA, COST_TANK);
                const ProductionPlan pProjAir = mProjAir.planBuilds(openA, L39_FLAK_COST);
                const std::string l39bMsg = "v5.15(prod-1a) Law 39b: projected wave-1+ costlier counters & projected air priced uniformly [noMd=" +
                    std::to_string(pNoProjMd.totalValue) + " withMd=" + std::to_string(pWithProjMd.totalValue) +
                    " projAirFlak=" + std::to_string(pProjAir.totalValue) + "]";
                expect(pNoProjMd.totalValue > pWithProjMd.totalValue && pProjAir.totalValue > 0, l39bMsg.c_str());

                // Law 39c: 10x OHKO guard fix (20% hit is not OHKO; 100% hit is OHKO).
                const auto buildLaw39c = [&](double guardRawDmg) {
                    ProductionModelInput inp;
                    inp.width = 10;
                    inp.height = L39_H;
                    inp.horizonTurns = 10;
                    inp.currentFunds = COST_BOAT + COST_INF;
                    inp.nextTurnIncome = COST_INF;
                    inp.computeOwnSiteSurpluses = false;
                    inp.computeEnemySiteSurpluses = false;
                    inp.planWorkBudget = TEST_WORK;
                    const auto isLandC = [](int x, int) { return x <= 2 || x >= 6; };
                    const auto isBeachC = [](int x, int y) { return (x == 2 || x == 6) && y == 2; };
                    inp.grids = {
                        makeGrid(10, L39_H, [&](int x, int y) { return isLandC(x, y) ? 1 : IMPASSABLE_COST; }),
                        makeGrid(10, L39_H, [&](int x, int y) { return (!isLandC(x, y) || isBeachC(x, y)) ? 1 : IMPASSABLE_COST; }),
                    };
                    ProductionUnitTemplate infT = makeAvTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF, 1, 1, -1, true, true, {0.0, 0.0});
                    infT.gridId = 0;
                    infT.captureRate = CAP_FULL;
                    infT.baseDamageVsEnemy = {0.0};
                    infT.returnDamageFromEnemy = {guardRawDmg};
                    infT.enemyFirstStrikeVsMe = {guardRawDmg};
                    infT.counterDamageWhenStruck = {0.0};
                    ProductionUnitTemplate boatT = makeAvTmpl(QStringLiteral("BLACK_BOAT"), COST_BOAT, MP_BOAT, 0, 0, -1, false, false, {0.0, 0.0});
                    boatT.gridId = 1;
                    boatT.isTransporter = true;
                    boatT.loadingPlace = 2;
                    boatT.unitType = static_cast<std::int32_t>(GameEnums::UnitType_Naval);
                    boatT.transportableTemplateIndices = {0};
                    boatT.hasExplicitTransportList = true;
                    std::vector<std::uint8_t> dockMask(static_cast<std::size_t>(10 * L39_H), 0);
                    dockMask[static_cast<std::size_t>(2 * 10 + 2)] = 1;
                    dockMask[static_cast<std::size_t>(2 * 10 + 6)] = 1;
                    boatT.canLoadAtCell = dockMask;
                    boatT.canUnloadAtCell = dockMask;
                    inp.templates = {infT, boatT};
                    inp.sites = {
                        {.tile = {0, 2}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}},
                        {.tile = {2, 2}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("HARBOUR"), .buildableTemplateIndices = {1}},
                    };
                    inp.properties = {
                        {.tile = {7, 2}, .income = COST_INF, .owner = OwnerSign::Neutral},
                        {.tile = {9, 2}, .income = COST_INF, .owner = OwnerSign::Neutral},
                    };
                    ProductionEnemyUnit guardE;
                    guardE.tile = {7, 2};
                    guardE.gridId = 0;
                    guardE.hp = static_cast<double>(UNIT_HP_STEPS);
                    guardE.replacementCost = COST_TANK;
                    guardE.movementPoints = MP_TANK;
                    guardE.canMoveAndFire = true;
                    guardE.directAttackSlots = 4;
                    inp.enemies = {guardE};
                    return inp;
                };
                const UnifiedProductionModel mWeakGuard(buildLaw39c(L39_DMG_WEAK_GUARD));
                const UnifiedProductionModel mOhkoGuard(buildLaw39c(L39_DMG_OHKO_GUARD));
                const auto & snapWeak = UnifiedProductionInternalAccess::fast(mWeakGuard).snap();
                const auto & snapOhko = UnifiedProductionInternalAccess::fast(mOhkoGuard).snap();
                const std::string l39cMsg = "v5.15(prod-1a) Law 39c: 10x OHKO guard fix (20% locks 1 city, 100% locks both) [weak=(" +
                    std::to_string(snapWeak.propIsGuardedFerry.size() > 0 ? snapWeak.propIsGuardedFerry[0] : -1) + "," +
                    std::to_string(snapWeak.propIsGuardedFerry.size() > 1 ? snapWeak.propIsGuardedFerry[1] : -1) + ") ohko=(" +
                    std::to_string(snapOhko.propIsGuardedFerry.size() > 0 ? snapOhko.propIsGuardedFerry[0] : -1) + "," +
                    std::to_string(snapOhko.propIsGuardedFerry.size() > 1 ? snapOhko.propIsGuardedFerry[1] : -1) + ")]";
                expect(snapWeak.propIsGuardedFerry.size() == 2 && snapOhko.propIsGuardedFerry.size() == 2 &&
                           snapWeak.propIsGuardedFerry[0] != 0 && snapWeak.propIsGuardedFerry[1] == 0 &&
                           snapOhko.propIsGuardedFerry[0] != 0 && snapOhko.propIsGuardedFerry[1] != 0,
                       l39cMsg.c_str());

                // Law 39d: own overrun site holdVal uses Class 4 delay instead of zeroed site.ownerIncome clamp.
                ProductionModelInput inpD;
                inpD.width = 6;
                inpD.height = 4;
                inpD.horizonTurns = 5;
                inpD.currentFunds = COST_INF;
                inpD.nextTurnIncome = COST_INF;
                inpD.computeOwnSiteSurpluses = false;
                inpD.computeEnemySiteSurpluses = false;
                inpD.planWorkBudget = TEST_WORK;
                inpD.grids = {makeGrid(6, 4, [](int x, int) { return x <= 3 ? 1 : IMPASSABLE_COST; })};
                ProductionUnitTemplate infD = makeAvTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF, 1, 1, -1, true, true, {0.0});
                infD.gridId = 0;
                infD.captureRate = CAP_FULL;
                inpD.templates = {infD};
                inpD.sites = {{.tile = {0, 1}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"),
                               .buildableTemplateIndices = {0}, .ownerIncome = 0, .overrunHoldValue = 0}};
                inpD.ownStrategicLoss.emplace(std::pair{0, 1}, L39_STRAT_LOSS);
                inpD.friendlyCombatUnits.push_back(ProductionFriendlyCombatUnit{
                    .tile = {5, 3}, .gridId = 0, .movementPoints = MP_INF, .minRange = 1, .maxRange = 1,
                    .canMoveAndFire = true, .liveCapital = COST_INF, .replacementCost = COST_INF, .templateIndex = 0});
                ProductionEnemyUnit eCapD;
                eCapD.tile = {1, 1};
                eCapD.gridId = 0;
                eCapD.hp = static_cast<double>(UNIT_HP_STEPS);
                eCapD.replacementCost = COST_TANK;
                eCapD.movementPoints = MP_TANK;
                eCapD.canMoveAndFire = true;
                eCapD.canCapture = true;
                eCapD.captureRate = CAP_FULL;
                eCapD.directAttackSlots = 4;
                inpD.enemies = {eCapD};
                const UnifiedProductionModel mHoldD(inpD);
                const auto & snapD = UnifiedProductionInternalAccess::fast(mHoldD).snap();
                const MilliFunds holdValD = !snapD.siteOneTurnHoldValue.empty() ? snapD.siteOneTurnHoldValue[0] : -1;
                const std::string l39dMsg = "v5.15(prod-1a) Law 39d: own overrun site holdVal equals Class 4 delay [got=" +
                    std::to_string(holdValD) + " expected=" + std::to_string(L39_EXPECTED_HOLD) + "]";
                expect(holdValD == L39_EXPECTED_HOLD, l39dMsg.c_str());
            }

            // Domain 2 (v515-prod-1b) Laws 40a-40e: N-unit/in-horizon counters, transport single-penalty + N-pad focus,
            // multi-capper own properties, 2x screen / tmpl.cost indirect clamps removed, and no global hasCombatPresence toggle.
            {
                constexpr MilliFunds L40_LANDER_COST = 12'000'000;
                constexpr MilliFunds L40_RECON_COST = 4'000'000;
                constexpr MilliFunds L40_ARTY_COST = 6'000'000;
                constexpr MilliFunds L40_MDTANK_COST = 16'000'000;
                constexpr MilliFunds L40_CITY_INC = 3'000'000;
                constexpr MilliFunds L40_HQ_LOSS = 30'000'000;
                constexpr std::int32_t L40_HORIZON = 6;
                constexpr double L40_DMG_INF_KILL = 100.0;
                constexpr double L40_DMG_SCRATCH_30 = 30.0;
                constexpr double L40_DMG_FOCUS_60 = 60.0;
                constexpr double L40_DMG_MD_VS_TANK = 105.0;
                constexpr double L40_DMG_TANK_VS_MD = 15.0;
                constexpr double L40_DMG_MD_VS_RECON = 105.0;

                // Law 40a: in-horizon counters > 1 turn away and 2+ counters accumulate instead of 1-turn / 1-unit caps.
                auto evalLaw40a = [&](int counterCount) -> MilliFunds {
                    ProductionModelInput inp;
                    inp.width = 16;
                    inp.height = 3;
                    inp.horizonTurns = L40_HORIZON;
                    inp.currentFunds = COST_TANK;
                    inp.nextTurnIncome = 0;
                    inp.computeOwnSiteSurpluses = false;
                    inp.computeEnemySiteSurpluses = false;
                    inp.planWorkBudget = TEST_WORK;
                    inp.grids = {makeGrid(16, 3, [](int, int) { return 1; })};
                    ProductionUnitTemplate tank = makeAvTmpl(QStringLiteral("LIGHT_TANK"), COST_TANK, MP_TANK, 1, 1, -1, true, false, {55.0});
                    tank.gridId = 0;
                    tank.baseDamageVsEnemy = {L40_DMG_INF_KILL};
                    tank.returnDamageFromEnemy = {0.0};
                    tank.enemyFirstStrikeVsMe = {0.0};
                    tank.counterDamageWhenStruck = {0.0};
                    ProductionEnemyUnit targetInf;
                    targetInf.tile = {3, 1};
                    targetInf.gridId = 0;
                    targetInf.hp = static_cast<double>(UNIT_HP_STEPS);
                    targetInf.replacementCost = COST_TANK;
                    targetInf.movementPoints = MP_INF;
                    targetInf.canMoveAndFire = true;
                    targetInf.directAttackSlots = 4;
                    inp.enemies = {targetInf};
                    for (int ci = 0; ci < counterCount; ++ci)
                    {
                        ProductionEnemyUnit counterMd;
                        counterMd.tile = {12, ci == 0 ? 0 : 2};
                        counterMd.gridId = 0;
                        counterMd.hp = static_cast<double>(UNIT_HP_STEPS);
                        counterMd.replacementCost = L40_MDTANK_COST;
                        counterMd.movementPoints = MP_TANK;
                        counterMd.canMoveAndFire = true;
                        counterMd.directAttackSlots = 4;
                        inp.enemies.push_back(counterMd);
                        tank.baseDamageVsEnemy.push_back(L40_DMG_TANK_VS_MD);
                        tank.returnDamageFromEnemy.push_back(L40_DMG_MD_VS_TANK);
                        tank.enemyFirstStrikeVsMe.push_back(L40_DMG_MD_VS_TANK);
                        tank.counterDamageWhenStruck.push_back(L40_DMG_TANK_VS_MD);
                    }
                    // Give equal local friendly cap so siteHasOvermatch is false, testing non-overmatch N-counter risk.
                    inp.friendlyCombatUnits.push_back(ProductionFriendlyCombatUnit{
                        .tile = {3, 0}, .gridId = 0, .movementPoints = MP_TANK, .minRange = 1, .maxRange = 1,
                        .canMoveAndFire = true, .liveCapital = L40_MDTANK_COST * 4,
                        .replacementCost = L40_MDTANK_COST * 4, .templateIndex = 0});
                    inp.templates = {tank};
                    inp.sites = {{.tile = {0, 1}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"),
                                  .buildableTemplateIndices = {0}}};
                    const UnifiedProductionModel mdl(inp);
                    const std::array<TilePoint, 1> openSites{{{0, 1}}};
                    const auto plan = mdl.planBuilds(openSites, COST_TANK);
                    return !plan.orders.empty() ? plan.orders.front().combatGain : 0;
                };
                const MilliFunds g0 = evalLaw40a(0);
                const MilliFunds g1 = evalLaw40a(1);
                const MilliFunds g2 = evalLaw40a(2);
                const std::string l40aMsg = "v5.15(prod-1b) Law 40a: 2-turn counters and 2-unit focus reduce gain strictly [g0=" +
                    std::to_string(g0) + " g1=" + std::to_string(g1) + " g2=" + std::to_string(g2) + "]";
                expect(g0 > g1 && g1 > g2, l40aMsg.c_str());

                // Law 40b: non-lethal transport hit subtracts hull loss once (no surviveFrac double-penalty), while 2x 60% focus kills on pad.
                auto evalLaw40b = [&](int padAttackers, double atkPct) -> std::pair<MilliFunds, MilliFunds> {
                    ProductionModelInput inp;
                    inp.width = 6;
                    inp.height = 3;
                    inp.horizonTurns = L40_HORIZON;
                    inp.currentFunds = L40_LANDER_COST;
                    inp.nextTurnIncome = L40_LANDER_COST;
                    inp.computeOwnSiteSurpluses = false;
                    inp.computeEnemySiteSurpluses = false;
                    inp.planWorkBudget = TEST_WORK;
                    // x=0 land (infantry), x=1 port/sea, x=2..3 sea, x=4..5 island land (city at 5,1).
                    auto landGrid = makeGrid(6, 3, [](int x, int) { return (x == 0 || x == 1 || x >= 4) ? 1 : IMPASSABLE_COST; });
                    auto seaGrid = makeGrid(6, 3, [](int x, int) { return (x >= 1 && x <= 4) ? 1 : IMPASSABLE_COST; });
                    inp.grids = {landGrid, seaGrid};
                    ProductionUnitTemplate inf = makeAvTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF, 1, 1, -1, false, true, {0.0, 0.0});
                    inf.gridId = 0;
                    inf.captureRate = CAP_FULL;
                    ProductionUnitTemplate lander = makeAvTmpl(QStringLiteral("LANDER"), L40_LANDER_COST, MP_TANK, 1, 1, -1, false, false, {0.0, 0.0});
                    lander.gridId = 1;
                    lander.unitType = GameEnums::UnitType_Naval;
                    lander.isTransporter = true;
                    lander.loadingPlace = 2;
                    lander.hasExplicitTransportList = true;
                    lander.transportableTemplateIndices = {0};
                    for (int ai = 0; ai < padAttackers; ++ai)
                    {
                        ProductionEnemyUnit striker;
                        striker.tile = {1, ai == 0 ? 0 : 2};
                        striker.gridId = 1;
                        striker.hp = static_cast<double>(UNIT_HP_STEPS);
                        striker.replacementCost = COST_TANK;
                        striker.movementPoints = 1;
                        striker.canMoveAndFire = true;
                        striker.unitType = GameEnums::UnitType_Naval;
                        striker.directAttackSlots = 4;
                        inp.enemies.push_back(striker);
                        inf.enemyFirstStrikeVsMe.push_back(0.0);
                        lander.enemyFirstStrikeVsMe.push_back(atkPct);
                    }
                    inp.templates = {inf, lander};
                    inp.sites = {
                        {.tile = {0, 1}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"),
                         .buildableTemplateIndices = {0}},
                        {.tile = {1, 1}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("HARBOUR"),
                         .buildableTemplateIndices = {1}},
                    };
                    inp.friendlyPassengers.push_back(ProductionFriendlyPassenger{
                        .tile = {0, 1}, .gridId = 0, .movementPoints = MP_INF, .canCapture = true,
                        .captureRate = CAP_FULL, .hasWeapons = false, .liveCapital = COST_INF, .templateIndex = 0});
                    inp.properties = {
                        {.tile = {5, 1}, .income = L40_CITY_INC, .owner = OwnerSign::Neutral, .claimedTurn = L40_HORIZON},
                    };
                    const UnifiedProductionModel mdl(inp);
                    std::vector<std::int32_t> claims{L40_HORIZON};
                    const auto & snap = UnifiedProductionInternalAccess::fast(mdl).snap();
                    const MilliFunds interceptLoss = snap.transportBySiteTmpl[1 * 2 + 1].maxInterceptLoss;
                    const MilliFunds gain = UnifiedProductionInternalAccess::evaluateTransportGain(
                        mdl, 1, 1, 0, claims, {}, 0, nullptr, 0, {}, nullptr, nullptr, 0);
                    return {gain, interceptLoss};
                };
                const auto [trClean, lossClean] = evalLaw40b(0, 0.0);
                const auto [trScratch, lossScratch] = evalLaw40b(1, L40_DMG_SCRATCH_30);
                const auto [trDualFocus, lossDualFocus] = evalLaw40b(2, L40_DMG_FOCUS_60);
                const std::string l40bMsg = "v5.15(prod-1b) Law 40b: non-lethal transport subtracts loss once and 2x 60% focus kills [clean=" +
                    std::to_string(trClean) + " scratch=" + std::to_string(trScratch) + " lossScratch=" + std::to_string(lossScratch) +
                    " dual=" + std::to_string(trDualFocus) + " lossDual=" + std::to_string(lossDualFocus) + "]";
                expect(trClean > lossScratch && lossScratch > 0 && trScratch == trClean - lossScratch &&
                           lossDualFocus >= L40_LANDER_COST && trDualFocus == 0,
                       l40bMsg.c_str());

                // Law 40c: 1 Tank serializes 2 unstarted cappers on the same 2-turn HQ, but 2 simultaneous properties or 1-turn capture keep full threat.
                {
                    constexpr std::int32_t L40C_W = 8;
                    constexpr std::int32_t L40C_H = 5;
                    constexpr std::int32_t L40C_SAME_HQ_Y = 2;
                    constexpr std::int32_t L40C_PROP2_Y = 4;
                    constexpr std::int32_t L40C_CAP_X = 3;
                    constexpr std::int32_t L40C_CAP_DIST2_X = 6;
                    constexpr std::int32_t L40C_SLOTS = 4;
                    const auto buildLaw40cInput = [&](bool twoSeparateProps, bool oneTurnCap) {
                        ProductionModelInput inp;
                        inp.width = L40C_W;
                        inp.height = L40C_H;
                        inp.horizonTurns = L40_HORIZON;
                        inp.currentFunds = COST_TANK;
                        inp.nextTurnIncome = COST_TANK;
                        inp.capturePointsToCapture = oneTurnCap ? CAP_FULL : (CAP_FULL * 2);
                        inp.computeOwnSiteSurpluses = false;
                        inp.computeEnemySiteSurpluses = false;
                        inp.planWorkBudget = TEST_WORK;
                        inp.grids = {makeGrid(L40C_W, L40C_H, [](int, int) { return 1; })};
                        ProductionUnitTemplate tank = makeAvTmpl(QStringLiteral("LIGHT_TANK"), COST_TANK, MP_TANK, 1, 1, -1, true, false, {55.0});
                        tank.gridId = 0;
                        tank.baseDamageVsEnemy = {L40_DMG_INF_KILL, L40_DMG_INF_KILL};
                        inp.templates = {tank};
                        inp.sites = {{.tile = {0, L40C_SAME_HQ_Y}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"),
                                      .buildableTemplateIndices = {0}}};
                        if (twoSeparateProps)
                        {
                            inp.ownProperties = {
                                {.tile = {2, 0}, .captureLoss = L40_HQ_LOSS, .income = L40_CITY_INC},
                                {.tile = {2, L40C_PROP2_Y}, .captureLoss = L40_HQ_LOSS, .income = L40_CITY_INC}};
                            inp.ownStrategicLoss.emplace(std::pair{2, 0}, L40_HQ_LOSS);
                            inp.ownStrategicLoss.emplace(std::pair{2, L40C_PROP2_Y}, L40_HQ_LOSS);
                        }
                        else
                        {
                            inp.ownProperties = {{.tile = {2, L40C_SAME_HQ_Y}, .captureLoss = L40_HQ_LOSS, .income = L40_CITY_INC}};
                            inp.ownStrategicLoss.emplace(std::pair{2, L40C_SAME_HQ_Y}, L40_HQ_LOSS);
                        }
                        inp.friendlyCombatUnits.push_back(ProductionFriendlyCombatUnit{
                            .tile = {1, L40C_SAME_HQ_Y}, .gridId = 0, .movementPoints = MP_TANK, .minRange = 1, .maxRange = 1,
                            .canMoveAndFire = true, .liveCapital = COST_TANK, .replacementCost = COST_TANK, .templateIndex = 0});
                        for (int ci = 0; ci < 2; ++ci)
                        {
                            ProductionEnemyUnit capE;
                            const std::int32_t capX = oneTurnCap ? L40C_CAP_DIST2_X : L40C_CAP_X;
                            std::int32_t capY = ci == 0 ? 1 : L40C_CAP_X;
                            if (twoSeparateProps)
                                capY = ci == 0 ? 0 : L40C_PROP2_Y;
                            capE.tile = {capX, capY};
                            capE.gridId = 0;
                            capE.hp = static_cast<double>(UNIT_HP_STEPS);
                            capE.replacementCost = COST_INF;
                            capE.movementPoints = MP_INF;
                            capE.canMoveAndFire = true;
                            capE.canCapture = true;
                            capE.captureRate = CAP_FULL;
                            capE.directAttackSlots = L40C_SLOTS;
                            inp.enemies.push_back(capE);
                        }
                        return inp;
                    };
                    const UnifiedProductionModel sameHqMdl(buildLaw40cInput(false, false));
                    const auto & sameTbl = UnifiedProductionInternalAccess::enemyThreatFromTurn(sameHqMdl);
                    const MilliFunds sameCap1 = (sameTbl.size() == 2 && sameTbl[0].size() > 1) ? sameTbl[0][1] : -1;
                    const MilliFunds sameCap2 = (sameTbl.size() == 2 && sameTbl[1].size() > 1) ? sameTbl[1][1] : -1;
                    const UnifiedProductionModel twoPropMdl(buildLaw40cInput(true, false));
                    const auto & twoTbl = UnifiedProductionInternalAccess::enemyThreatFromTurn(twoPropMdl);
                    const MilliFunds twoCap2 = (twoTbl.size() == 2 && twoTbl[1].size() > 1) ? twoTbl[1][1] : 0;
                    const UnifiedProductionModel oneTurnMdl(buildLaw40cInput(false, true));
                    const auto & oneTbl = UnifiedProductionInternalAccess::enemyThreatFromTurn(oneTurnMdl);
                    const MilliFunds oneCap2 = (oneTbl.size() == 2 && oneTbl[1].size() > 1) ? oneTbl[1][1] : 0;
                    const std::string l40cMsg = "v5.15(prod-1c) Law 40c: 1 Tank covers 2 serialized cappers on same 2-turn HQ [same1=" +
                        std::to_string(sameCap1) + ",same2=" + std::to_string(sameCap2) +
                        "] while 2 separate props [two2=" + std::to_string(twoCap2) +
                        "] and 1-turn cap [one2=" + std::to_string(oneCap2) + "] retain full stake";
                    expect(sameCap1 == 0 && sameCap2 == 0 && twoCap2 > COST_TANK && oneCap2 > COST_TANK, l40cMsg.c_str());
                }

                // Law 40d: $4k Recon screening $7k Tank passes without 2x cliff, and $6k Arty zone denial is not clamped to $6k.
                {
                    ProductionModelInput inp;
                    inp.width = 8;
                    inp.height = 3;
                    inp.horizonTurns = L40_HORIZON;
                    inp.currentFunds = COST_TANK;
                    inp.nextTurnIncome = COST_TANK;
                    inp.computeOwnSiteSurpluses = false;
                    inp.computeEnemySiteSurpluses = false;
                    inp.planWorkBudget = TEST_WORK;
                    inp.grids = {makeGrid(8, 3, [](int, int) { return 1; })};
                    ProductionUnitTemplate recon = makeAvTmpl(QStringLiteral("RECON"), L40_RECON_COST, MP_TANK, 1, 1, -1, true, false, {0.0, 0.0, 0.0});
                    recon.gridId = 0;
                    recon.baseDamageVsEnemy = {1.0};
                    recon.enemyFirstStrikeVsMe = {L40_DMG_MD_VS_RECON};
                    recon.counterDamageWhenStruck = {1.0};
                    ProductionUnitTemplate tank = makeAvTmpl(QStringLiteral("LIGHT_TANK"), COST_TANK, MP_TANK, 1, 1, -1, true, false, {0.0, 0.0, 0.0});
                    tank.gridId = 0;
                    tank.baseDamageVsEnemy = {L40_DMG_TANK_VS_MD};
                    tank.returnDamageFromEnemy = {L40_DMG_MD_VS_TANK};
                    tank.enemyFirstStrikeVsMe = {L40_DMG_MD_VS_TANK};
                    tank.counterDamageWhenStruck = {L40_DMG_TANK_VS_MD};
                    ProductionUnitTemplate arty = makeAvTmpl(QStringLiteral("ARTILLERY"), L40_ARTY_COST, MP_TANK, 2, 3, -1, false, false, {0.0, 0.0, 0.0});
                    arty.gridId = 0;
                    arty.baseDamageVsEnemy = {5.0};
                    arty.enemyFirstStrikeVsMe = {0.0};
                    inp.templates = {recon, tank, arty};
                    inp.sites = {{.tile = {0, 1}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"),
                                  .buildableTemplateIndices = {0, 1, 2}}};
                    inp.friendlyDirectCapital = COST_TANK;
                    inp.friendlyDirectVehicleCount = 1;
                    inp.friendlyCombatUnits.push_back(ProductionFriendlyCombatUnit{
                        .tile = {1, 1}, .gridId = 0, .movementPoints = MP_TANK, .minRange = 1, .maxRange = 1,
                        .canMoveAndFire = true, .liveCapital = COST_TANK, .replacementCost = COST_TANK, .templateIndex = 1});
                    inp.ownStrategicLoss.emplace(std::pair{2, 1}, L40_HQ_LOSS);
                    ProductionEnemyUnit enemyMd;
                    enemyMd.tile = {3, 1};
                    enemyMd.gridId = 0;
                    enemyMd.hp = static_cast<double>(UNIT_HP_STEPS);
                    enemyMd.replacementCost = L40_MDTANK_COST;
                    enemyMd.movementPoints = MP_TANK;
                    enemyMd.canMoveAndFire = true;
                    enemyMd.canCapture = true;
                    enemyMd.captureRate = CAP_FULL;
                    enemyMd.directAttackSlots = 4;
                    inp.enemies = {enemyMd};
                    const UnifiedProductionModel mdl(inp);
                    const MilliFunds reconScreen = UnifiedProductionInternalAccess::evaluateScreenGainFrom(
                        mdl, 0, 0, 0, {0, 1}, 1, false, COST_TANK, 1, 0, 0, {});
                    ProductionModelInput artyInp = inp;
                    artyInp.currentFunds = L40_ARTY_COST;
                    artyInp.nextTurnIncome = 0;
                    artyInp.sites[0].buildableTemplateIndices = {2};
                    artyInp.friendlyDirectCapital = COST_TANK * 4;
                    artyInp.friendlyDirectVehicleCount = 4;
                    artyInp.friendlyScreenBodies = 4;
                    const UnifiedProductionModel artyMdl(artyInp);
                    const std::array<TilePoint, 1> artySites{{{0, 1}}};
                    const auto artyPlan = artyMdl.planBuilds(artySites, L40_ARTY_COST);
                    const MilliFunds artyZone = artyPlan.totalValue - artyPlan.saveOnlyValue;
                    const std::string l40dMsg = "v5.15(prod-1b) Law 40d: 4k Recon screens 7k Tank (>0) and 6k Arty zone denial uncapped (>6k) [reconScreen=" +
                        std::to_string(reconScreen) + " artyZone=" + std::to_string(artyZone) + "]";
                    expect(reconScreen > 0 && artyZone > L40_ARTY_COST, l40dMsg.c_str());
                }

                // Law 40e: capper captures undefended enemy city even with $0 friendly combat capital (no global hasCombatPresence toggle).
                {
                    ProductionModelInput inp;
                    inp.width = 6;
                    inp.height = 3;
                    inp.horizonTurns = L40_HORIZON;
                    inp.currentFunds = COST_INF;
                    inp.nextTurnIncome = COST_INF;
                    inp.computeOwnSiteSurpluses = false;
                    inp.computeEnemySiteSurpluses = false;
                    inp.planWorkBudget = TEST_WORK;
                    inp.grids = {makeGrid(6, 3, [](int, int) { return 1; })};
                    ProductionUnitTemplate inf = makeAvTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF, 1, 1, -1, false, true, {0.0});
                    inf.gridId = 0;
                    inf.captureRate = CAP_FULL;
                    inp.templates = {inf};
                    inp.sites = {{.tile = {0, 1}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"),
                                  .buildableTemplateIndices = {0}}};
                    inp.properties = {
                        {.tile = {2, 1}, .income = L40_CITY_INC, .owner = OwnerSign::Enemy, .claimedTurn = L40_HORIZON},
                    };
                    const UnifiedProductionModel mdl(inp);
                    std::vector<std::int32_t> claims{L40_HORIZON};
                    const MilliFunds capGain = UnifiedProductionInternalAccess::evaluateCapperGain(
                        mdl, 0, 0, 0, 0, claims, {}, 0, {}, nullptr, nullptr, nullptr, nullptr, {}, nullptr);
                    const std::string l40eMsg = "v5.15(prod-1b) Law 40e: capper claims undefended enemy city without global combat presence [capGain=" +
                        std::to_string(capGain) + "]";
                    expect(capGain > 0, l40eMsg.c_str());
                }
            }
            expect(checkLawATWithdrawalReplay(false) && checkLawATWithdrawalReplay(true),
                   "v5.15(Law AT): withdrawing an opener replays the surviving shot and counter on both sides");
            expect(checkLawAUAlternativeWave(false) && checkLawAUAlternativeWave(true),
                   "v5.15(Law AU): withdrawing or redirecting a lethal opener admits a conserving replacement wave on both sides");
            expect(checkLawAVBridgeHandoff(false, false) && checkLawAVBridgeHandoff(true, false) &&
                   checkLawAVBridgeHandoff(false, true) && checkLawAVBridgeHandoff(true, true),
                   "v5.15(Law AV): a legal pass-through or multi-vacater bridge handoff precedes the follower shot on both sides");
            expect(checkLawAWSuperadditiveProductionBound(false) && checkLawAWSuperadditiveProductionBound(true),
                   "v5.15(Law AW): production pruning upper bound preserves superadditive multi-enemy cover synergy on both sides");
            expect(checkLawAXSafeFiringSquareAndCancel(false) && checkLawAXSafeFiringSquareAndCancel(true),
                   "v5.15(Law AX): E0 direct replies use safer legal firing squares when profitable and still cancel when withdrawal beats every square");
            expect(checkLawAYSameTurnRendezvousResupply(false) && checkLawAYSameTurnRendezvousResupply(true),
                   "v5.15(Law AY): same-turn rendezvous resupply orders recipient before supplier and credits refilled fuel and ammo symmetrically");
            expect(checkLawAZPostShiftPolishAndHqCapture(false) && checkLawAZPostShiftPolishAndHqCapture(true),
                   "v5.15(Law AZ): open enemy HQ capture and higher-value single-unit stays survive board shifts on both sides");
            const std::string baErr0 = checkLawBATransportToLandStockContinuity(false);
            const std::string baErr1 = checkLawBATransportToLandStockContinuity(true);
            const std::string baMsg = "v5.15(Law BA): multi-seat island drop and justified same-island fast-ferry beat waiting and no-op load-unload symmetrically " + baErr0 + " " + baErr1;
            expect(baErr0.empty() && baErr1.empty(), baMsg.c_str());
            const std::string bbErr0 = checkLawBBCombatSeaFerryAndConvoyPooling(false);
            const std::string bbErr1 = checkLawBBCombatSeaFerryAndConvoyPooling(true);
            const std::string bbMsg = "v5.15(Law BB): combat sea ferry convoy pooling raises beachhead value while refusing Turn-0 suicide unloads symmetrically " + bbErr0 + " " + bbErr1;
            expect(bbErr0.empty() && bbErr1.empty(), bbMsg.c_str());
            expect(checkLawBCMoveAndFireIndirectChase(false) && checkLawBCMoveAndFireIndirectChase(true),
                   "v5.15(Law BC): move-and-fire indirect repositioning closer on uncornered water outscores staying out of range symmetrically");
            const std::string bdErr0 = checkLawBDForwardProductionSiteSurplus(false);
            const std::string bdErr1 = checkLawBDForwardProductionSiteSurplus(true);
            const std::string bdMsg = "v5.15(Law BD): domain-agnostic forward neutral ports and modded production sites earn positive surplus on both sides " + bdErr0 + " " + bdErr1;
            expect(bdErr0.empty() && bdErr1.empty(), bdMsg.c_str());
            expect(checkLawBEOffenseAwareSafeE0Dodge(false) && checkLawBEOffenseAwareSafeE0Dodge(true),
                   "v5.15(Law BE): offense-aware safe E0 dodge prioritizes killing active ground-threatening Bomber over harmless equal-cost Fighter");
            const std::string bfErr = checkLawBFUniversalCounterSaturationAndIntraWaveDeterrence();
            const std::string bfMsg = "v5.15(Law BF): single low-attrition counter saturates multi-air threat and deters reactive enemy counter-spawn within the same wave " + bfErr;
            expect(bfErr.empty(), bfMsg.c_str());
        }

        void testV515Cap1aTransportLaws(ExpectFn expect)
        {
            // Law 1a-1: MasterAssignmentProblem::incompatible honors multi-slot transport capacity (> 1).
            {
                static constexpr qint32 ID_LDR = 7601, ID_I1 = 7602, ID_I2 = 7603;
                static constexpr std::uint64_t SESS_2 = 7600, SESS_1 = 7605;
                auto makeLoad = [](qint32 ki, TilePoint orig, int slotCount) {
                    CandidateBundle c = makePosCand(ki, orig, {0, 0}, COST_INF);
                    ServiceFacts sf;
                    sf.partnerUnitId = 0;
                    sf.serviceKind = ServiceActionKind::Load;
                    sf.partnerKnowledgeIndex = 0;
                    sf.transportSlotsAvailable = slotCount;
                    c.bundle.components.push_back(serviceComponent(sf));
                    return c;
                };
                const auto b2 = buildProb(SESS_2, {{ID_LDR, {0, 0}}, {ID_I1, {1, 0}}, {ID_I2, {0, 1}}},
                    {{0, ID_LDR, {makePosCand(0, {0, 0}, {0, 0}, COST_LANDER)}},
                     {1, ID_I1, {makePosCand(1, {1, 0}, {1, 0}, COST_INF), makeLoad(1, {1, 0}, 2)}},
                     {2, ID_I2, {makePosCand(2, {0, 1}, {0, 1}, COST_INF), makeLoad(2, {0, 1}, 2)}}},
                    {NO_STOCK_ROW, NO_STOCK_ROW, NO_STOCK_ROW});
                const auto b1 = buildProb(SESS_1, {{ID_LDR, {0, 0}}, {ID_I1, {1, 0}}, {ID_I2, {0, 1}}},
                    {{0, ID_LDR, {makePosCand(0, {0, 0}, {0, 0}, COST_LANDER)}},
                     {1, ID_I1, {makePosCand(1, {1, 0}, {1, 0}, COST_INF), makeLoad(1, {1, 0}, 1)}},
                     {2, ID_I2, {makePosCand(2, {0, 1}, {0, 1}, COST_INF), makeLoad(2, {0, 1}, 1)}}},
                    {NO_STOCK_ROW, NO_STOCK_ROW, NO_STOCK_ROW});
                expect(!b2.problem->incompatible({1, 1}, {2, 1}) && b1.problem->incompatible({1, 1}, {2, 1}),
                       "v5.15(1a-1): multi-slot transport allows 2 co-boarding Loads while 1-slot transport stays exclusive");
            }
            // Law 1a-2: ACTION_UNLOAD requires both transport and passenger grids passable on dock dTile (Shoal/Beach yes, open Sea no).
            {
                static constexpr int W = 5, H = 1, DOCK_X = 2, UNLOAD_X = 3, CITY_X = 4;
                static constexpr qint32 ID_BOAT = 7611, ID_CARGO = 7612;
                static constexpr std::uint64_t SESS_SEA = 7610, SESS_BEACH = 7615;
                auto runDockCase = [&](std::uint64_t sess, bool dockPassableToInfantry) {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    const int infMinX = dockPassableToInfantry ? DOCK_X : UNLOAD_X;
                    loc->grids = {makeGrid(W, H, [infMinX](int x, int) { return x >= infMinX ? 1 : -1; }),
                                  makeGrid(W, H, [](int x, int) { return x <= DOCK_X ? 1 : -1; })};
                    auto pBoat = makePawn(ID_BOAT, {0, 0}, MP_BOAT, COST_BOAT, false, false, 1, 1);
                    pBoat.hasNativeWeapon = false; pBoat.transportCapacity = true; pBoat.loadingPlace = 2; pBoat.loadedCargoKis = {1};
                    auto pCargo = makePawn(ID_CARGO, INVALID_TILE, MP_INF, COST_INF, false, false, 0, 0);
                    pCargo.present = false; pCargo.capper = true; pCargo.carrierKnowledgeIndex = 0;
                    loc->units = {pBoat, pCargo};
                    loc->transportUnloadTerrainMask[0] = std::vector<std::uint8_t>(static_cast<std::size_t>(W * H), 1);
                    KnownUnit kBoat = makeKnown({0, 0}, 0, MP_BOAT, 1, 1, false, true, false);
                    KnownUnit kCargo = makeKnown({0, 0}, 0, MP_INF, 1, 1, true, true, false);
                    kCargo.carrier = 0; kCargo.canCapture = true; kCargo.captureRate = CAP_FULL;
                    const auto k = BattlefieldKnowledge::forTest(W, H, {kBoat, kCargo});
                    const std::vector<PropertyFacts> props{makeProp(CITY_X, 0, NO_OWNER)};
                    const auto field = makeEmptyField(W);
                    const auto built = buildProb(sess, {{ID_BOAT, {0, 0}}, {NO_UNIT, INVALID_TILE}},
                        {{0, ID_BOAT, {makePosCand(0, {0, 0}, {0, 0}, COST_BOAT)}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const std::array<int, 1> ch{0};
                    return ev.evaluate(ch);
                };
                const UnifiedTeamScore scSea = runDockCase(SESS_SEA, false);
                const UnifiedTeamScore scBeach = runDockCase(SESS_BEACH, true);
                expect(scSea.valid && scSea.worstEconomicValue == 0 && scBeach.valid && scBeach.worstEconomicValue > 0,
                       "v5.15(1a-2): Black Boat on open Sea books 0 unload while shared Shoal/Beach dock books positive ferry value");
            }
            // Law 1a-3: Partial unload preserves remaining aboard cargo continuation value.
            {
                static constexpr int W = 6, H = 2, DOCK_X = 2, U1_X = 3, C1_X = 4, C2_X = 5;
                static constexpr qint32 ID_LDR = 7621, ID_C1 = 7622, ID_C2 = 7623;
                static constexpr std::uint64_t SESS_2 = 7620, SESS_1 = 7625;
                auto runCase = [&](std::uint64_t sess, bool twoCargo) {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int x, int) { return x >= DOCK_X ? 1 : -1; }),
                                  makeGrid(W, H, [](int x, int) { return x <= DOCK_X ? 1 : -1; })};
                    auto pLdr = makePawn(ID_LDR, {DOCK_X, 0}, MP_BOAT, COST_LANDER, false, false, 1, 1);
                    pLdr.hasNativeWeapon = false; pLdr.transportCapacity = true; pLdr.loadingPlace = 2;
                    pLdr.loadedUnitCount = twoCargo ? 2 : 1;
                    pLdr.loadedCargoKis = twoCargo ? std::vector<int>{1, 2} : std::vector<int>{1};
                    auto pC1 = makePawn(ID_C1, INVALID_TILE, MP_INF, COST_INF, false, false, 0, 0);
                    pC1.present = false; pC1.capper = true; pC1.carrierKnowledgeIndex = 0;
                    auto pC2 = makePawn(ID_C2, INVALID_TILE, MP_INF, COST_INF, false, false, 0, 0);
                    pC2.present = false; pC2.capper = true; pC2.carrierKnowledgeIndex = 0;
                    loc->units = twoCargo ? std::vector<CombatPawn>{pLdr, pC1, pC2} : std::vector<CombatPawn>{pLdr, pC1};
                    loc->transportUnloadTerrainMask[0] = std::vector<std::uint8_t>(static_cast<std::size_t>(W * H), 1);
                    KnownUnit kLdr = makeKnown({DOCK_X, 0}, 0, MP_BOAT, 1, 1, false, true, false);
                    KnownUnit kC = makeKnown({DOCK_X, 0}, 0, MP_INF, 1, 1, true, true, false);
                    kC.carrier = 0; kC.canCapture = true; kC.captureRate = CAP_FULL;
                    const auto k = BattlefieldKnowledge::forTest(
                        W, H, twoCargo ? std::vector<KnownUnit>{kLdr, kC, kC} : std::vector<KnownUnit>{kLdr, kC});
                    const std::vector<PropertyFacts> props{makeProp(C1_X, 0, NO_OWNER), makeProp(C2_X, 1, NO_OWNER)};
                    const auto field = makeEmptyField(W);
                    CandidateBundle waitLdr = makePosCand(0, {DOCK_X, 0}, {DOCK_X, 0}, COST_LANDER);
                    CandidateBundle unloadOne = makePosCand(0, {DOCK_X, 0}, {DOCK_X, 0}, COST_LANDER);
                    ServiceFacts sf;
                    sf.cargoSlot = 0; sf.cargoKnowledgeIndex = 1;
                    sf.serviceKind = ServiceActionKind::Unload; sf.unloadTile = {U1_X, 0};
                    unloadOne.bundle.components.push_back(serviceComponent(sf));
                    std::vector<KnownUnitLink> links{{ID_LDR, {DOCK_X, 0}}, {NO_UNIT, INVALID_TILE}};
                    if (twoCargo) links.push_back({NO_UNIT, INVALID_TILE});
                    const auto built = buildProb(sess, links, {{0, ID_LDR, {waitLdr, unloadOne}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const std::array<int, 1> ch{1};
                    return ev.evaluate(ch);
                };
                const UnifiedTeamScore s2 = runCase(SESS_2, true);
                const UnifiedTeamScore s1 = runCase(SESS_1, false);
                expect(s2.valid && s1.valid && s2.worstEconomicValue > s1.worstEconomicValue,
                       "v5.15(1a-3): partial unload of 1 cargo keeps 2nd still-aboard cargo value intact");
            }
            // Law 1a-4: Short TurnLimit stockHorizon < 10 does not clamp ferry horizon up to 10; broke side books 0 virtual cappers.
            {
                static constexpr int W = 12, H = 1, SHORT_H = 3, LAND_X = 9, CITY_X = 11;
                static constexpr qint32 ID_BOAT = 7631, ID_CARGO = 7632;
                static constexpr std::uint64_t SESS = 7630;
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W; loc->height = H;
                loc->grids = {makeGrid(W, H, [](int x, int) { return x >= LAND_X - 1 ? 1 : -1; }),
                              makeGrid(W, H, [](int x, int) { return x < LAND_X ? 1 : -1; })};
                auto pBoat = makePawn(ID_BOAT, {0, 0}, MP_INF, COST_BOAT, false, false, 1, 1);
                pBoat.hasNativeWeapon = false; pBoat.transportCapacity = true; pBoat.loadingPlace = 1; pBoat.loadedCargoKis = {1};
                auto pCargo = makePawn(ID_CARGO, INVALID_TILE, MP_INF, COST_INF, false, false, 0, 0);
                pCargo.present = false; pCargo.capper = true; pCargo.carrierKnowledgeIndex = 0;
                loc->units = {pBoat, pCargo};
                loc->transportUnloadTerrainMask[0] = std::vector<std::uint8_t>(static_cast<std::size_t>(W * H), 1);
                KnownUnit kBoat = makeKnown({0, 0}, 0, MP_INF, 1, 1, false, true, false);
                KnownUnit kCargo = makeKnown({0, 0}, 0, MP_INF, 1, 1, true, true, false);
                kCargo.carrier = 0; kCargo.canCapture = true; kCargo.captureRate = CAP_FULL;
                const auto k = BattlefieldKnowledge::forTest(W, H, {kBoat, kCargo});
                const std::vector<PropertyFacts> props{makeProp(CITY_X, 0, NO_OWNER)};
                const auto field = PropertyStockDiagnosticFixture::line({.width = W, .horizon = SHORT_H, .points = CAP_POINTS,
                    .rate = CAP_FULL, .movementPoints = MP_INF, .rowX = 0, .carried = 0,
                    .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {}});
                const auto built = buildProb(SESS, {{ID_BOAT, {0, 0}}, {NO_UNIT, INVALID_TILE}},
                    {{0, ID_BOAT, {makePosCand(0, {0, 0}, {0, 0}, COST_BOAT)}}}, {NO_STOCK_ROW});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                const std::array<int, 1> ch{0};
                const UnifiedTeamScore sc = ev.evaluate(ch);
                expect(sc.valid && sc.worstEconomicValue == 0,
                       "v5.15(1a-4): ferry horizon honors short stockHorizon < 10 without clamping up to 10");
            }
            // Law 1a-5: Combat drop rejects suicide Recon vs Mega Tank (no min(uCap, tCap) heuristic clamp).
            {
                static constexpr int W = 5, H = 1, DOCK_X = 2, LAND_X = 3, MEGA_X = 4;
                static constexpr double RECON_VS_MEGA = 1.0, MEGA_VS_RECON = 195.0;
                static constexpr MilliFunds COST_RECON = 4'000'000;
                static constexpr qint32 ID_LDR = 7641, ID_REC = 7642, ID_MEGA = 7643;
                static constexpr std::uint64_t SESS = 7640;
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W; loc->height = H;
                loc->grids = {makeGrid(W, H, [](int x, int) { return x >= DOCK_X ? 1 : -1; }),
                              makeGrid(W, H, [](int x, int) { return x <= DOCK_X ? 1 : -1; })};
                auto pLdr = makePawn(ID_LDR, {0, 0}, MP_BOAT, COST_LANDER, false, false, 1, 1);
                pLdr.hasNativeWeapon = false; pLdr.transportCapacity = true; pLdr.loadingPlace = 1; pLdr.loadedCargoKis = {1};
                auto pRec = makePawn(ID_REC, INVALID_TILE, MP_TANK, COST_RECON, false, false, 0, 0);
                pRec.present = false; pRec.carrierKnowledgeIndex = 0;
                auto pMega = makePawn(ID_MEGA, {MEGA_X, 0}, MP_ARTY, COST_BSHIP, true, false, 0, 0);
                loc->units = {pLdr, pRec, pMega};
                loc->transportUnloadTerrainMask[0] = std::vector<std::uint8_t>(static_cast<std::size_t>(W * H), 1);
                loc->weapon = [](int a, int d, int dist) {
                    if (dist != 1) return 0.0;
                    if (a == 1 && d == 2) return RECON_VS_MEGA;
                    if (a == 2 && d == 1) return MEGA_VS_RECON;
                    return 0.0;
                };
                KnownUnit kRec = makeKnown({0, 0}, 0, MP_TANK, 1, 1, true, true, false);
                kRec.carrier = 0;
                const auto k = BattlefieldKnowledge::forTest(W, H, {
                    makeKnown({0, 0}, 0, MP_BOAT, 1, 1, false, true, false),
                    kRec,
                    makeKnown({MEGA_X, 0}, 1, MP_ARTY, 1, 1, true, true, false)});
                const std::vector<PropertyFacts> props;
                const auto field = makeEmptyField(W);
                const auto built = buildProb(SESS, {{ID_LDR, {0, 0}}, {NO_UNIT, INVALID_TILE}, {ID_MEGA, {MEGA_X, 0}}},
                    {{0, ID_LDR, {makePosCand(0, {0, 0}, {0, 0}, COST_LANDER)}}}, {NO_STOCK_ROW});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                const std::array<int, 1> ch{0};
                const UnifiedTeamScore sc = ev.evaluate(ch);
                expect(sc.valid && sc.worstEconomicValue <= 0,
                       "v5.15(1a-5): combat drop prices exact weapon matchup and rejects Recon suicide into Mega Tank");
            }
        }

        void testV515Cap1bStockVictoryLaws(ExpectFn expect)
        {
            // Law 1b-1: deliveredTurnAfterReply applies enemy reply across every capture turn (no 1-turn reply cap).
            {
                static constexpr double HP_FULL = 10.0, HP_AFTER_E0 = 4.0;
                const CaptureWalkInput in{
                    .carriedPoints = 0, .hp = HP_FULL, .rateBonus = 0,
                    .pointsToCapture = CAP_POINTS, .horizonTurns = HORIZON_STD};
                const std::int32_t delivered = deliveredTurnAfterReply(in, HP_AFTER_E0);
                expect(delivered == NO_DELIVERY_TURN,
                       "v5.15(1b-1): deliveredTurnAfterReply repeats enemy reply on turn 2+ so 10->4 HP capper dies before finishing");
            }
            // Law 1b-2: Loaded enemy transport is priced once (transport ledger) and never 2x double-counted in enemyStratRisk.
            {
                static constexpr int W = 6, H = 1, DOCK_X = 2, LAND_X = 3, HQ_X = 4;
                static constexpr qint32 ID_F = 7701, ID_ET = 7702, ID_EC = 7703;
                static constexpr std::uint64_t SESS = 7700;
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W; loc->height = H;
                loc->grids = {makeGrid(W, H, [](int x, int) { return x >= DOCK_X ? 1 : -1; }),
                              makeGrid(W, H, [](int x, int) { return x <= DOCK_X ? 1 : -1; })};
                auto pF = makePawn(ID_F, {W - 1, 0}, MP_INF, COST_INF, false, false, 0, 0);
                pF.capper = true;
                auto pET = makePawn(ID_ET, {0, 0}, MP_BOAT, COST_BOAT, true, false, 1, 1);
                pET.hasNativeWeapon = false; pET.transportCapacity = true; pET.loadingPlace = 2;
                pET.loadedUnitCount = 1; pET.loadedCargoKis = {2};
                auto pEC = makePawn(ID_EC, INVALID_TILE, MP_INF, COST_INF, true, false, 0, 0);
                pEC.present = false; pEC.capper = true; pEC.carrierKnowledgeIndex = 1;
                loc->units = {pF, pET, pEC};
                loc->transportUnloadTerrainMask[1] = std::vector<std::uint8_t>(static_cast<std::size_t>(W * H), 1);
                KnownUnit kF = makeKnown({W - 1, 0}, 0, MP_INF, 1, 1, true, true, false);
                kF.canCapture = true; kF.captureRate = CAP_FULL;
                KnownUnit kET = makeKnown({0, 0}, 1, MP_BOAT, 1, 1, false, true, false);
                KnownUnit kEC = makeKnown({0, 0}, 1, MP_INF, 1, 1, true, true, false);
                kEC.carrier = 1; kEC.canCapture = true; kEC.captureRate = CAP_FULL;
                const auto k = BattlefieldKnowledge::forTest(W, H, {kF, kET, kEC});
                const std::vector<PropertyFacts> props{makeProp(HQ_X, 0, 0, false, ObjectiveKind::Headquarters)};
                const auto field = makeEmptyField(W);
                const auto built = buildProb(SESS, {{ID_F, {W - 1, 0}}, {ID_ET, {0, 0}}, {NO_UNIT, INVALID_TILE}},
                    {{0, ID_F, {makePosCand(0, {W - 1, 0}, {W - 1, 0}, COST_INF)}}}, {NO_STOCK_ROW});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                const std::array<int, 1> ch{0};
                const UnifiedTeamScore sc = ev.evaluate(ch);
                expect(sc.valid && sc.transportValue < 0 && sc.ownCaptureRisk == 0,
                       "v5.15(1b-2): loaded enemy transport is priced once in transportValue with zero enemyStratRisk double-count");
            }
            // Law 1b-3: Pre-deployed zero-production repair affordability bounds repair by owner funds + dawn income.
            {
                static constexpr int W = 4, H = 1;
                static constexpr qint32 ID_TANK = 7711;
                static constexpr double WOUNDED_HP = 5.0;
                static constexpr std::uint64_t SESS_BROKE = 7710, SESS_FUNDED = 7715;
                auto evalRepairCase = [&](std::uint64_t sess, MilliFunds funds, bool ownsTown) {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    loc->observerFunds = funds;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    auto pT = makePawn(ID_TANK, {0, 0}, MP_TANK, COST_TANK, false, false, 0, 0);
                    pT.realHp = WOUNDED_HP;
                    loc->units = {pT};
                    loc->canRepairOnTerrain = [](int, TilePoint t) { return t.x == 0 && t.y == 0; };
                    loc->repairStepsOnTerrain = [](int, TilePoint) { return 2; };
                    KnownUnit kT = makeKnown({0, 0}, 0, MP_TANK, 1, 1, true, true, false);
                    kT.hpRounded = CAP_HALF;
                    const auto k = BattlefieldKnowledge::forTest(W, H, {kT});
                    PropertyFacts pad = makeProp(0, 0, 0);
                    pad.repairTypeMask = 1;
                    // Factoryless map zeros incomePerTurn while rawIncomePerTurn preserves town income for repair affordability.
                    pad.incomePerTurn = 0;
                    pad.baseIncome = 0;
                    pad.rawIncomePerTurn = ownsTown ? RAW_INC : 0;
                    const std::vector<PropertyFacts> props{pad};
                    const auto field = makeEmptyField(W);
                    CandidateBundle waitTank = makePosCand(0, {0, 0}, {0, 0}, COST_TANK);
                    waitTank.actor.hpSteps = CAP_HALF;
                    auto rf = std::make_shared<ReplyFacts>(*waitTank.replyFacts);
                    rf->actorRealHp = WOUNDED_HP;
                    waitTank.replyFacts = std::move(rf);
                    const auto built = buildProb(sess, {{ID_TANK, {0, 0}}},
                        {{0, ID_TANK, {waitTank}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const std::array<int, 1> ch{0};
                    return ev.evaluate(ch).worstEconomicValue;
                };
                const MilliFunds brokeRepair = evalRepairCase(SESS_BROKE, 0, false);
                const MilliFunds fundedRepair = evalRepairCase(SESS_FUNDED, 0, true);
                expect(brokeRepair == 0 && fundedRepair > 0,
                       "v5.15(1b-3): repair steps bound by owner funds + dawn income so broke side books 0 and town income unlocks repair");
            }
            // Law 1b-4: computeSideStealthUncertainty mirrors symmetrically for enemy units facing our live stealthed unit.
            {
                static constexpr int W = 5, H = 1, EN_X = 3;
                static constexpr qint32 ID_SUB = 7721, ID_EBS = 7722;
                static constexpr std::uint64_t SESS = 7720;
                static constexpr double SUB_VS_BS = 65.0;
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W; loc->height = H;
                loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                auto pSub = makePawn(ID_SUB, {0, 0}, MP_SUB, COST_SUB, false, false, 0, 0);
                pSub.isStealthed = true; pSub.canStealth = true;
                auto pEn = makePawn(ID_EBS, {EN_X, 0}, MP_ARTY, COST_BSHIP, true, false, 0, 0);
                loc->units = {pSub, pEn};
                loc->weapon = [](int a, int d, int dist) {
                    if (a == 0 && d == 1 && dist == 1) return SUB_VS_BS;
                    return 0.0;
                };
                const auto k = BattlefieldKnowledge::forTest(W, H, {
                    makeKnown({0, 0}, 0, MP_SUB, 1, 1, true, true, false),
                    makeKnown({EN_X, 0}, 1, MP_ARTY, ARTY_MIN_R, BSHIP_MAX_R, true, false, false)});
                const std::vector<PropertyFacts> props;
                const auto field = makeEmptyField(W);
                const auto built = buildProb(SESS, {{ID_SUB, {0, 0}}, {ID_EBS, {EN_X, 0}}},
                    {{0, ID_SUB, {makePosCand(0, {0, 0}, {0, 0}, COST_SUB)}}}, {NO_STOCK_ROW});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                const std::array<int, 1> ch{0};
                const UnifiedTeamScore sc = ev.evaluate(ch);
                expect(sc.valid && sc.worstEconomicValue > 0,
                       "v5.15(1b-4): enemy stealth uncertainty mirrors symmetrically against our live stealthed Sub ambush");
            }
            // Law A (v5.15-ghost-wall): Vacating an unmoved friendly blocker opens the corridor for E0 enemy strikes.
            {
                static constexpr int W = 6, H = 2, BLOCKER_X = 2, FIRE_X = 3, ARTY_X = 4;
                static constexpr qint32 ID_BLOCKER = 7731, ID_ARTY = 7732, ID_ETANK = 7733;
                static constexpr std::uint64_t SESS_HOLD = 7730, SESS_VACATE = 7735;
                static constexpr double TANK_VS_ARTY = 70.0;
                auto evalWallCase = [&](std::uint64_t sess, TilePoint blockerDest) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int x, int y) { return (y == 0 || x == BLOCKER_X) ? 1 : IMPASSABLE_COST; })};
                    loc->units = {
                        makePawn(ID_BLOCKER, {BLOCKER_X, 0}, MP_INF, COST_INF, false, false, 0, 0),
                        makePawn(ID_ARTY, {ARTY_X, 0}, MP_ARTY, COST_ARTY, false, false, 0, 0),
                        makePawn(ID_ETANK, {0, 0}, MP_TANK, COST_TANK, true, false, 0, 0),
                    };
                    loc->weapon = [](int a, int d, int dist) {
                        if (a == 2 && d == 1 && dist == 1) return TANK_VS_ARTY;
                        return 0.0;
                    };
                    const auto k = BattlefieldKnowledge::forTest(W, H, {
                        makeKnown({BLOCKER_X, 0}, 0, MP_INF, 1, 1, false, true, false),
                        makeKnown({ARTY_X, 0}, 0, MP_ARTY, ARTY_MIN_R, ARTY_MAX_R, true, false, false),
                        makeKnown({0, 0}, 1, MP_TANK, 1, 1, true, true, false),
                    });
                    // Unmoved own units are excluded from static pre-move blockers; CombatReplyPosition resolves post-F0 walls.
                    const std::vector<TilePoint> occTiles{{0, 0}, {ARTY_X, 0}};
                    const AttackOpportunityField oppField = AttackOpportunityField::build(
                        W, H, std::vector<AttackerSpec>{{2, 0, 0, MP_TANK, 1, 1, true, &loc->grids[0]}}, occTiles);
                    auto tileFacts = std::make_shared<ReplyTileFacts>();
                    tileFacts->target = {ARTY_X, 0};
                    if (oppField.threatened(ARTY_X, 0))
                    {
                        tileFacts->shooters.push_back(ReplyShooterFacts{
                            .slot = 0, .shooterIndex = 2, .tile = {0, 0}, .dayStartHpSteps = UNIT_HP_STEPS,
                            .distance = 1, .live = true, .direct = true, .firingTiles = {{FIRE_X, 0}}, .cost = COST_TANK});
                    }
                    CandidateBundle artyWait = makePosCand(1, {ARTY_X, 0}, {ARTY_X, 0}, COST_ARTY);
                    auto rf = std::make_shared<ReplyFacts>(*artyWait.replyFacts);
                    rf->tile = tileFacts;
                    rf->shots = {ReplyShotBase{TANK_VS_ARTY, TANK_VS_ARTY, 0.0}};
                    artyWait.replyFacts = std::move(rf);
                    const std::vector<PropertyFacts> props;
                    const auto built = buildProb(
                        sess, {{ID_BLOCKER, {BLOCKER_X, 0}}, {ID_ARTY, {ARTY_X, 0}}, {ID_ETANK, {0, 0}}},
                        {{0, ID_BLOCKER, {makePosCand(0, {BLOCKER_X, 0}, blockerDest, COST_INF)}},
                         {1, ID_ARTY, {artyWait}}},
                        {NO_STOCK_ROW, NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W), props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const std::array<int, 2> ch{0, 0};
                    const UnifiedTeamScore sc = ev.evaluate(ch);
                    return sc.valid ? sc.realizedMaterial : 1;
                };
                const MilliFunds holdRealized = evalWallCase(SESS_HOLD, {BLOCKER_X, 0});
                const MilliFunds vacateRealized = evalWallCase(SESS_VACATE, {BLOCKER_X, 1});
                expect(holdRealized == 0 && vacateRealized < 0,
                       "v5.15(Law A): holding blocker blocks E0 corridor (realized=0) while vacating exposes Arty to E0 strike");
            }
            // Law B (v5.15-f1-exec-filter): Execute branch books F1 punishment once in realizedMaterial and spends F1 retaliator.
            {
                static constexpr int W = 4, H = 1;
                static constexpr qint32 ID_F1 = 7741, ID_F0 = 7742, ID_ETANK = 7743;
                static constexpr std::uint64_t SESS = 7740;
                static constexpr MilliFunds COST_BAIT = 4000000;
                static constexpr double LETHAL_DMG = 120.0;
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W; loc->height = H;
                loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                loc->units = {
                    makePawn(ID_F1, {0, 0}, MP_TANK, COST_TANK, false, false, 0, 0),
                    makePawn(ID_F0, {2, 0}, MP_INF, COST_BAIT, false, false, 0, 0),
                    makePawn(ID_ETANK, {1, 0}, MP_TANK, COST_TANK, true, false, 0, 0),
                };
                loc->weapon = [](int a, int d, int dist) {
                    if (dist != 1) return 0.0;
                    if (a == 2 && d == 1) return LETHAL_DMG;
                    if (a == 0 && d == 2) return LETHAL_DMG;
                    return 0.0;
                };
                loc->ownFire = [](int, TilePoint, int, double, double, std::array<int, 2>) { return OwnFireReport{}; };
                const auto k = BattlefieldKnowledge::forTest(W, H, {
                    makeKnown({0, 0}, 0, MP_TANK, 1, 1, true, true, false),
                    makeKnown({2, 0}, 0, MP_INF, 1, 1, false, true, false),
                    makeKnown({1, 0}, 1, MP_TANK, 1, 1, true, true, false),
                });
                auto tileFacts = std::make_shared<ReplyTileFacts>();
                tileFacts->target = {2, 0};
                tileFacts->shooters.push_back(ReplyShooterFacts{
                    .slot = 0, .shooterIndex = 2, .tile = {1, 0}, .dayStartHpSteps = UNIT_HP_STEPS,
                    .distance = 1, .live = true, .direct = true, .firingTiles = {{1, 0}}, .cost = COST_TANK});
                CandidateBundle f0Wait = makePosCand(1, {2, 0}, {2, 0}, COST_BAIT);
                auto rf = std::make_shared<ReplyFacts>(*f0Wait.replyFacts);
                rf->tile = tileFacts;
                rf->shots = {ReplyShotBase{LETHAL_DMG, LETHAL_DMG, 0.0}};
                f0Wait.replyFacts = std::move(rf);
                const std::vector<PropertyFacts> props;
                const auto built = buildProb(
                    SESS, {{ID_F1, {0, 0}}, {ID_F0, {2, 0}}, {ID_ETANK, {1, 0}}},
                    {{0, ID_F1, {makePosCand(0, {0, 0}, {0, 0}, COST_TANK)}},
                     {1, ID_F0, {f0Wait}}},
                    {NO_STOCK_ROW, NO_STOCK_ROW});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W), props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                const std::array<int, 2> ch{0, 0};
                ReplyPassEvaluation econEval;
                const UnifiedTeamScore sc = ev.evaluate(ch, nullptr, &econEval);
                const auto f1Dbg = ev.testF1RetaliationResult(econEval);
                const MilliFunds expectedExecRealized = COST_TANK - COST_BAIT;
                const std::string lbMsg = "v5.15(Law B): Execute branch credits F1 kill once in realizedMaterial and spends F1 unit with zero forwardCoverage double-kill [real=" +
                    std::to_string(sc.realizedMaterial) + " fwd=" + std::to_string(sc.forwardCoverage) +
                    " shots=" + std::to_string(econEval.shots.size()) +
                    " ftx=" + std::to_string(econEval.shots.empty() ? -9 : econEval.shots[0].firingTile.x) +
                    " det=" + std::to_string(f1Dbg.deterredShooters.size()) +
                    " f1tot=" + std::to_string(f1Dbg.total) +
                    " f1mm=" + std::to_string(f1Dbg.minimaxTotal) + "]";
                expect(sc.valid && sc.realizedMaterial == expectedExecRealized && sc.forwardCoverage == 0, lbMsg.c_str());
            }
            // Law C (v5.15-cover-reuse): Single cover defender shoots once per turn; overwhelm beats cover, suicide wave stays 0, and mirror is exact.
            {
                static constexpr int W = 12, H = 3, DEF_X = 7, COV_X = 10, RKT_MIN_R = 3, RKT_MAX_R = 5;
                static constexpr qint32 ID_A1 = 7751, ID_A2 = 7752, ID_D1 = 7753, ID_D2 = 7754, ID_COV = 7755;
                static constexpr MilliFunds COST_RKT_COV = 15000000;
                static constexpr double OVERWHELM_DMG = 60.0, SUICIDE_DMG = 30.0, RKT_COVER_DMG = 85.0;
                auto evalCoverScenario = [&](std::uint64_t sess, int attackerCount, double attDmg, bool swapped) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    std::vector<CombatPawn> pawns;
                    std::vector<KnownUnit> knowns;
                    std::vector<KnownUnitLink> initPos;
                    std::vector<AssignmentActor> actors;
                    std::vector<std::int32_t> stockRows;
                    const bool attEnemy = swapped;
                    const bool defEnemy = !swapped;
                    const qint32 attOwner = attEnemy ? 1 : 0;
                    const qint32 defOwner = defEnemy ? 1 : 0;
                    const std::array<TilePoint, 2> attTiles{TilePoint{0, 0}, TilePoint{0, 2}};
                    for (int i = 0; i < attackerCount; ++i)
                    {
                        const qint32 uid = i == 0 ? ID_A1 : ID_A2;
                        pawns.push_back(makePawn(uid, attTiles[static_cast<std::size_t>(i)], MP_TANK, COST_TANK, attEnemy, false, 0, 0));
                        knowns.push_back(makeKnown(attTiles[static_cast<std::size_t>(i)], attOwner, MP_TANK, 1, 1, true, true, false));
                        initPos.push_back({uid, attTiles[static_cast<std::size_t>(i)]});
                        if (!attEnemy)
                        {
                            const int ki = static_cast<int>(pawns.size()) - 1;
                            actors.push_back(AssignmentActor{ki, uid, {makePosCand(ki, attTiles[static_cast<std::size_t>(i)], attTiles[static_cast<std::size_t>(i)], COST_TANK)}});
                            stockRows.push_back(NO_STOCK_ROW);
                        }
                    }
                    const int firstDefIdx = static_cast<int>(pawns.size());
                    const std::array<TilePoint, 2> defTiles{TilePoint{DEF_X, 0}, TilePoint{DEF_X, 2}};
                    for (int i = 0; i < 2; ++i)
                    {
                        const qint32 uid = i == 0 ? ID_D1 : ID_D2;
                        pawns.push_back(makePawn(uid, defTiles[static_cast<std::size_t>(i)], 0, COST_TANK, defEnemy, false, 0, 0));
                        knowns.push_back(makeKnown(defTiles[static_cast<std::size_t>(i)], defOwner, 0, 0, 0, false, false, false));
                        initPos.push_back({uid, defTiles[static_cast<std::size_t>(i)]});
                        if (!defEnemy)
                        {
                            const int ki = static_cast<int>(pawns.size()) - 1;
                            actors.push_back(AssignmentActor{ki, uid, {makePosCand(ki, defTiles[static_cast<std::size_t>(i)], defTiles[static_cast<std::size_t>(i)], COST_TANK)}});
                            stockRows.push_back(NO_STOCK_ROW);
                        }
                    }
                    const int covIdx = static_cast<int>(pawns.size());
                    auto pCov = makePawn(ID_COV, {COV_X, 1}, 0, COST_RKT_COV, defEnemy, false, 0, 0);
                    pawns.push_back(pCov);
                    knowns.push_back(makeKnown({COV_X, 1}, defOwner, 0, RKT_MIN_R, RKT_MAX_R, true, false, false));
                    initPos.push_back({ID_COV, {COV_X, 1}});
                    if (!defEnemy)
                    {
                        actors.push_back(AssignmentActor{covIdx, ID_COV, {makePosCand(covIdx, {COV_X, 1}, {COV_X, 1}, COST_RKT_COV)}});
                        stockRows.push_back(NO_STOCK_ROW);
                    }
                    loc->units = std::move(pawns);
                    loc->weapon = [firstDefIdx, covIdx, attDmg](int a, int d, int dist) {
                        if (a < firstDefIdx && d >= firstDefIdx && d < covIdx && dist == 1)
                            return attDmg;
                        if (a == covIdx && d < firstDefIdx && dist >= RKT_MIN_R && dist <= RKT_MAX_R)
                            return RKT_COVER_DMG;
                        return 0.0;
                    };
                    const auto k = BattlefieldKnowledge::forTest(W, H, knowns);
                    const std::vector<PropertyFacts> props;
                    const auto built = buildProb(sess, initPos, actors, stockRows);
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W), props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const std::vector<int> ch(actors.size(), 0);
                    const UnifiedTeamScore sc = ev.evaluate(ch);
                    return sc.valid ? sc.forwardCoverage : -1;
                };
                const MilliFunds solo1v1 = evalCoverScenario(7750, 1, OVERWHELM_DMG, false);
                const MilliFunds wave2v1 = evalCoverScenario(7752, 2, OVERWHELM_DMG, false);
                const MilliFunds suicide2v1 = evalCoverScenario(7754, 2, SUICIDE_DMG, false);
                const MilliFunds mirrorWave = evalCoverScenario(7756, 2, OVERWHELM_DMG, true);
                expect(solo1v1 == 0 && wave2v1 > 0 && suicide2v1 == 0 && mirrorWave == -wave2v1,
                       "v5.15(Law C): 1v1 deterred (0), 2v1 overwhelm > 0, 2v1 suicide wave == 0, and mirror symmetry exact");
            }
            // Law D (v5.15-boostie-nodup): Same-turn load+unload boostie never double-counts HQ capture in transportValue on top of postReplyStock.
            {
                static constexpr int W = 8, H = 2, INF_X = 3, APC_X = 4, EN_X = 7;
                static constexpr qint32 ID_INF = 7761, ID_APC = 7762, ID_ET = 7763;
                static constexpr MilliFunds COST_APC = 5'000'000;
                // Law D (v5.15-boostie-nodup): Same-turn LOAD+UNLOAD boostie updates regular stock to unloadTile once and earns 0 transportValue.
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W; loc->height = H;
                loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                auto pInf = makePawn(ID_INF, {INF_X, 0}, MP_INF, COST_INF, false, false, 0, 0);
                pInf.capper = true;
                auto pApc = makePawn(ID_APC, {APC_X, 0}, MP_TANK, COST_APC, false, false, 0, 0);
                pApc.hasNativeWeapon = false; pApc.transportCapacity = true; pApc.loadingPlace = 1;
                pApc.compatiblePassengerKis = {0};
                auto pEt = makePawn(ID_ET, {EN_X, 1}, 0, COST_TANK, true, false, 0, 0);
                loc->units = {pInf, pApc, pEt};
                loc->weapon = [](int, int, int) { return 0.0; };
                KnownUnit kInf = makeKnown({INF_X, 0}, 0, MP_INF, 1, 1, false, true, false);
                kInf.canCapture = true; kInf.captureRate = CAP_FULL;
                KnownUnit kApc = makeKnown({APC_X, 0}, 0, MP_TANK, 0, 0, false, false, false);
                KnownUnit kEt = makeKnown({EN_X, 1}, 1, 0, 0, 0, false, false, false);
                const auto k = BattlefieldKnowledge::forTest(W, H, {kInf, kApc, kEt});
                const std::vector<PropertyFacts> props{makeProp(0, 0, 1, false, ObjectiveKind::Headquarters)};
                PropertyStockField field = PropertyStockDiagnosticFixture::line({
                    .width = W, .horizon = HORIZON_STD, .points = CAP_POINTS, .rate = CAP_FULL,
                    .movementPoints = MP_INF, .rowX = INF_X, .carried = 0,
                    .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                    .columns = {{.x = 0, .income = INC_CITY, .owner = OwnerSign::Enemy}}});
                CandidateBundle cInfWalk = makePosCand(0, {INF_X, 0}, {INF_X, 0}, COST_INF);
                CandidateBundle cInfLoad = makePosCand(0, {INF_X, 0}, {APC_X, 0}, COST_INF);
                {
                    ServiceFacts sf;
                    sf.serviceKind = ServiceActionKind::Load;
                    sf.partnerUnitId = 1;
                    sf.transportSlotsAvailable = 1;
                    cInfLoad.bundle.components.push_back(serviceComponent(sf));
                }
                CandidateBundle cApcWait = makePosCand(1, {APC_X, 0}, {APC_X, 0}, COST_APC);
                CandidateBundle cApcUnload = makePosCand(1, {APC_X, 0}, {APC_X + 1, 1}, COST_APC);
                {
                    ServiceFacts sf;
                    sf.serviceKind = ServiceActionKind::Unload;
                    sf.partnerUnitId = 0;
                    sf.cargoSlot = 0;
                    sf.cargoKnowledgeIndex = 0;
                    sf.unloadTile = {APC_X + 1, 0};
                    cApcUnload.bundle.components.push_back(serviceComponent(sf));
                }
                const auto built = buildProb(
                    7760U, {{ID_INF, {INF_X, 0}}, {ID_APC, {APC_X, 0}}, {ID_ET, {EN_X, 1}}},
                    {{0, ID_INF, {cInfWalk, cInfLoad}}, {1, ID_APC, {cApcWait, cApcUnload}}}, {0, NO_STOCK_ROW});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                const UnifiedTeamScore scWalk = ev.evaluate(std::array<int, 2>{0, 0});
                const UnifiedTeamScore scBoostie = ev.evaluate(std::array<int, 2>{1, 1});
                const std::string ldMsg = "v5.15(Law D): same-turn load+unload boostie must not double-count HQ in transportValue [walkSt=" +
                    std::to_string(scWalk.postReplyStock) + " boostTr=" + std::to_string(scBoostie.transportValue) +
                    " boostSt=" + std::to_string(scBoostie.postReplyStock) + "]";
                expect(scWalk.valid && scBoostie.valid && scWalk.postReplyStock > 0 &&
                       scBoostie.postReplyStock > 0 && scBoostie.postReplyStock < scWalk.postReplyStock &&
                       scBoostie.transportValue == 0 && scBoostie.worstEconomicValue < scWalk.worstEconomicValue,
                       ldMsg.c_str());
            }
            // Law E (v5.15-hq-cascade-continuous): Continuous postOvermatchSurvivalHp without binary concededMask cliff + surviving-capital HQ cascade.
            {
                static constexpr int W = 8, H = 1, ET_X = 5, FT_X = 4;
                static constexpr qint32 ID_INF = 7771, ID_FT = 7772, ID_ET = 7773;
                static constexpr double KILL_DMG_E = 120.0, EVEN_DMG_E = 60.0;
                // E1: Killing enemy unit in F0 must deduct its capital from enemy HQ elimination cascade (zero double-count).
                auto locE = std::make_shared<CombatTerrain>();
                locE->width = W; locE->height = H;
                locE->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                auto pInfE = makePawn(ID_INF, {0, 0}, MP_INF, COST_INF, false, false, 0, 0);
                pInfE.capper = true;
                auto pFtE = makePawn(ID_FT, {FT_X, 0}, MP_TANK, COST_TANK, false, false, 0, 0);
                auto pEtE = makePawn(ID_ET, {ET_X, 0}, 0, COST_TANK, true, false, 0, 0);
                locE->units = {pInfE, pFtE, pEtE};
                locE->weapon = [](int, int, int) { return 0.0; };
                locE->ownFire = [](int a, TilePoint, int d, double, double, std::array<int, 2>) {
                    if (a == 1 && d == 2) return OwnFireReport{.damage = KILL_DMG_E, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                    return OwnFireReport{};
                };
                KnownUnit kInfE = makeKnown({0, 0}, 0, MP_INF, 1, 1, false, true, false);
                kInfE.canCapture = true; kInfE.captureRate = CAP_FULL; kInfE.capturePoints = CAP_FULL;
                const auto kE = BattlefieldKnowledge::forTest(W, H, {
                    kInfE,
                    makeKnown({FT_X, 0}, 0, MP_TANK, 1, 1, true, true, false),
                    makeKnown({ET_X, 0}, 1, 0, 0, 0, false, false, false)});
                const std::vector<PropertyFacts> propsE{makeProp(0, 0, 1, false, ObjectiveKind::Headquarters)};
                CandidateBundle cInfE = makePosCand(0, {0, 0}, {0, 0}, COST_INF);
                CandidateBundle cFtWait = makePosCand(1, {FT_X, 0}, {FT_X, 0}, COST_TANK);
                CandidateBundle cFtKill = makePosCand(1, {FT_X, 0}, {FT_X, 0}, COST_TANK);
                {
                    FireFacts ff;
                    ff.targetUnitId = 2; ff.targetTile = {ET_X, 0}; ff.targetReplacementCost = COST_TANK;
                    ff.targetHpSteps = UNIT_HP_STEPS; ff.targetRealHp = static_cast<double>(UNIT_HP_STEPS);
                    ff.damageSteps = UNIT_HP_STEPS; ff.counterSteps = 0;
                    ff.isolated = OwnFireReport{.damage = KILL_DMG_E, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                    cFtKill.bundle.components.push_back(fireComponent(ff));
                }
                const auto builtE = buildProb(
                    7770U, {{ID_INF, {0, 0}}, {ID_FT, {FT_X, 0}}, {ID_ET, {ET_X, 0}}},
                    {{0, ID_INF, {cInfE}}, {1, ID_FT, {cFtWait, cFtKill}}}, {NO_STOCK_ROW, NO_STOCK_ROW});
                std::int64_t workE = TEST_WORK; locE->workLeft = &workE; const ReplyBoard boardE = mkBoard(W, H, locE);
                UnifiedTeamEvaluator evE(*builtE.problem, kE, makeEmptyField(W), propsE, *locE, boardE, 1, workE, neutralHqFn(), zeroSlotsFn());
                const UnifiedTeamScore scAlive = evE.evaluate(std::array<int, 2>{0, 0});
                const UnifiedTeamScore scDead = evE.evaluate(std::array<int, 2>{0, 1});
                // E2: postOvermatchSurvivalHp stays continuous across the fLoss == fEarned boundary (no binary concededMask cliff in postReplyStock).
                static constexpr double COUNTER_LOW = 59.0, COUNTER_HIGH = 61.0;
                auto evalBoundary = [&](std::uint64_t sess, double friendlyCounterDmg) -> UnifiedTeamScore {
                    auto loc2 = std::make_shared<CombatTerrain>();
                    loc2->width = W; loc2->height = H;
                    loc2->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    auto pFInf = makePawn(ID_INF, {0, 0}, MP_INF, COST_INF, false, false, 0, 0);
                    pFInf.capper = true;
                    auto pEInf = makePawn(ID_ET, {1, 0}, MP_INF, COST_INF, true, false, 0, 0);
                    loc2->units = {pFInf, pEInf};
                    loc2->weapon = [friendlyCounterDmg](int a, int d, int dist) {
                        if (dist != 1) return 0.0;
                        if (a == 1 && d == 0) return EVEN_DMG_E;
                        if (a == 0 && d == 1) return friendlyCounterDmg;
                        return 0.0;
                    };
                    KnownUnit kFInf = makeKnown({0, 0}, 0, MP_INF, 1, 1, true, true, false);
                    kFInf.canCapture = true; kFInf.captureRate = CAP_FULL; kFInf.capturePoints = CAP_FULL;
                    const auto k2 = BattlefieldKnowledge::forTest(W, H, {
                        kFInf,
                        makeKnown({1, 0}, 1, MP_INF, 1, 1, true, true, false)});
                    const std::vector<PropertyFacts> props2{makeProp(0, 0, 1, false, ObjectiveKind::Headquarters)};
                    PropertyStockField field2 = PropertyStockDiagnosticFixture::line({
                        .width = W, .horizon = HORIZON_STD, .points = CAP_POINTS, .rate = CAP_FULL,
                        .movementPoints = MP_INF, .rowX = 0, .carried = CAP_FULL,
                        .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                        .columns = {{.x = 0, .income = INC_CITY, .owner = OwnerSign::Enemy}}});
                    const auto built2 = buildProb(
                        sess, {{ID_INF, {0, 0}}, {ID_ET, {1, 0}}},
                        {{0, ID_INF, {makePosCand(0, {0, 0}, {0, 0}, COST_INF)}}}, {0});
                    std::int64_t work2 = TEST_WORK; loc2->workLeft = &work2; const ReplyBoard board2 = mkBoard(W, H, loc2);
                    UnifiedTeamEvaluator ev2(*built2.problem, k2, field2, props2, *loc2, board2, 1, work2, neutralHqFn(), zeroSlotsFn());
                    return ev2.evaluate(std::array<int, 1>{0});
                };
                const UnifiedTeamScore sc59 = evalBoundary(7774U, COUNTER_LOW);
                const UnifiedTeamScore sc61 = evalBoundary(7776U, COUNTER_HIGH);
                const MilliFunds stockJump = std::llabs(sc61.postReplyStock - sc59.postReplyStock);
                const std::string leMsg = "v5.15(Law E): surviving HQ cascade excludes F0 kills and postReplyStock is continuous across conceded boundary [aliveSt=" +
                    std::to_string(scAlive.postReplyStock) + " deadSt=" + std::to_string(scDead.postReplyStock) +
                    " st59=" + std::to_string(sc59.postReplyStock) + " st61=" + std::to_string(sc61.postReplyStock) + "]";
                expect(scAlive.valid && scDead.valid && sc59.valid && sc61.valid &&
                       scAlive.postReplyStock >= COST_TANK / 2 &&
                       scDead.postReplyStock == 0 &&
                       stockJump <= COST_INF,
                       leMsg.c_str());
            }
            // Law F (v5.15-indirect-extra-cap): Indirect units get 1 symmetric forward shot without corner-retreat safeEnd farming.
            {
                static constexpr int W = 14, H = 1, CLOSE_X = 7, EN1_X = 11, EN2_X = 12;
                static constexpr qint32 ID_ARTY = 7781, ID_E1 = 7782, ID_E2 = 7783;
                static constexpr double ARTY_VS_TANK = 70.0;
                auto evalIndirect = [&](std::uint64_t sess, TilePoint artyPos) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    loc->units = {
                        makePawn(ID_ARTY, artyPos, MP_ARTY, COST_ARTY, false, false, 0, 0),
                        makePawn(ID_E1, {EN1_X, 0}, 0, COST_TANK, true, false, 0, 0),
                        makePawn(ID_E2, {EN2_X, 0}, 0, COST_TANK, true, false, 0, 0),
                    };
                    loc->weapon = [](int a, int d, int dist) {
                        if (a == 0 && (d == 1 || d == 2) && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R)
                            return ARTY_VS_TANK;
                        return 0.0;
                    };
                    const auto k = BattlefieldKnowledge::forTest(W, H, {
                        makeKnown(artyPos, 0, MP_ARTY, ARTY_MIN_R, ARTY_MAX_R, true, false, false),
                        makeKnown({EN1_X, 0}, 1, 0, 0, 0, false, false, false),
                        makeKnown({EN2_X, 0}, 1, 0, 0, 0, false, false, false)});
                    const auto built = buildProb(
                        sess, {{ID_ARTY, artyPos}, {ID_E1, {EN1_X, 0}}, {ID_E2, {EN2_X, 0}}},
                        {{0, ID_ARTY, {makePosCand(0, artyPos, artyPos, COST_ARTY)}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const UnifiedTeamScore sc = ev.evaluate(std::array<int, 1>{0});
                    return sc.valid ? sc.forwardCoverage : -1;
                };
                const MilliFunds fwdClose = evalIndirect(7780U, {CLOSE_X, 0});
                const MilliFunds fwdCorner = evalIndirect(7782U, {0, 0});
                const std::string lfMsg = "v5.15(Law F): indirect gets 1 forward shot capped <= 1 target and close beats corner [close=" +
                    std::to_string(fwdClose) + " corner=" + std::to_string(fwdCorner) + "]";
                expect(fwdClose > 0 && fwdClose <= COST_TANK && fwdClose > fwdCorner, lfMsg.c_str());
            }
            // Law G (User Bridge Chokepoint Tactical Puzzle): Tank plugs single river bridge backed by Artillery instead of crossing to lose both.
            {
                static constexpr int W = 7, H = 3, BRIDGE_X = 3, E1_X = 4, E2_X = 5;
                static constexpr qint32 ID_FT = 7791, ID_FA = 7792, ID_ET1 = 7793, ID_ET2 = 7794;
                static constexpr double TANK_VS_TANK = 55.0, TANK_VS_ARTY = 70.0, ARTY_VS_TANK = 70.0;
                static constexpr double TANK_CTR_EST = 25.0;
                auto loc = std::make_shared<CombatTerrain>();
                loc->width = W; loc->height = H;
                loc->grids = {makeGrid(W, H, [](int x, int y) { return (x == BRIDGE_X && y != 1) ? IMPASSABLE_COST : 1; })};
                loc->units = {
                    makePawn(ID_FT, {2, 0}, MP_TANK, COST_TANK, false, false, 0, 0),
                    makePawn(ID_FA, {2, 1}, MP_ARTY, COST_ARTY, false, false, 0, 0),
                    makePawn(ID_ET1, {E1_X, 1}, MP_TANK, COST_TANK, true, false, 0, 0),
                    makePawn(ID_ET2, {E2_X, 1}, MP_TANK, COST_TANK, true, false, 0, 0),
                };
                loc->weapon = [](int a, int d, int dist) {
                    if (a == 1 && (d == 2 || d == 3) && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R) return ARTY_VS_TANK;
                    if (dist != 1) return 0.0;
                    if (a == 0 && (d == 2 || d == 3)) return TANK_VS_TANK;
                    if ((a == 2 || a == 3) && d == 0) return TANK_VS_TANK;
                    if ((a == 2 || a == 3) && d == 1) return TANK_VS_ARTY;
                    return 0.0;
                };
                loc->ownFire = [](int a, TilePoint, int d, double, double, std::array<int, 2>) {
                    if (a == 0 && d == 2) return OwnFireReport{.damage = TANK_VS_TANK, .counter = TANK_CTR_EST, .weapon = 0, .counterWeapon = 0};
                    if ((a == 2 || a == 3) && d == 0) return OwnFireReport{.damage = TANK_VS_TANK, .counter = TANK_CTR_EST, .weapon = 0, .counterWeapon = 0};
                    if ((a == 2 || a == 3) && d == 1) return OwnFireReport{.damage = TANK_VS_ARTY, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                    return OwnFireReport{};
                };
                const auto k = BattlefieldKnowledge::forTest(W, H, {
                    makeKnown({2, 0}, 0, MP_TANK, 1, 1, true, true, false),
                    makeKnown({2, 1}, 0, MP_ARTY, ARTY_MIN_R, ARTY_MAX_R, true, false, false),
                    makeKnown({E1_X, 1}, 1, MP_TANK, 1, 1, true, true, false),
                    makeKnown({E2_X, 1}, 1, MP_TANK, 1, 1, true, true, false)});
                CandidateBundle cTankPlug = makePosCand(0, {2, 0}, {BRIDGE_X, 1}, COST_TANK);
                {
                    auto tfPlug = std::make_shared<ReplyTileFacts>();
                    tfPlug->target = {BRIDGE_X, 1};
                    tfPlug->shooters.push_back(ReplyShooterFacts{
                        .slot = 0, .shooterIndex = 2, .tile = {E1_X, 1}, .dayStartHpSteps = UNIT_HP_STEPS,
                        .distance = 1, .live = true, .direct = true, .firingTiles = {{E1_X, 1}}, .cost = COST_TANK});
                    auto rfPlug = std::make_shared<ReplyFacts>(*cTankPlug.replyFacts);
                    rfPlug->tile = tfPlug;
                    rfPlug->shots.assign(tfPlug->shooters.size(), ReplyShotBase{TANK_VS_TANK, TANK_VS_TANK, TANK_VS_TANK});
                    cTankPlug.replyFacts = std::move(rfPlug);
                }
                CandidateBundle cTankCross = makePosCand(0, {2, 0}, {E1_X, 0}, COST_TANK);
                {
                    FireFacts ff;
                    ff.targetUnitId = 2; ff.targetTile = {E1_X, 1}; ff.targetReplacementCost = COST_TANK;
                    ff.targetHpSteps = UNIT_HP_STEPS; ff.targetRealHp = static_cast<double>(UNIT_HP_STEPS);
                    ff.damageSteps = CAP_HALF; ff.counterSteps = 2;
                    ff.isolated = OwnFireReport{.damage = TANK_VS_TANK, .counter = TANK_CTR_EST, .weapon = 0, .counterWeapon = 0};
                    cTankCross.bundle.components.push_back(fireComponent(ff));
                    auto tfCross = std::make_shared<ReplyTileFacts>();
                    tfCross->target = {E1_X, 0};
                    tfCross->shooters.push_back(ReplyShooterFacts{
                        .slot = 0, .shooterIndex = 2, .tile = {E1_X, 1}, .dayStartHpSteps = UNIT_HP_STEPS,
                        .distance = 1, .live = true, .direct = true, .firingTiles = {{E1_X, 1}}, .cost = COST_TANK});
                    tfCross->shooters.push_back(ReplyShooterFacts{
                        .slot = 1, .shooterIndex = 3, .tile = {E2_X, 1}, .dayStartHpSteps = UNIT_HP_STEPS,
                        .distance = 1, .live = true, .direct = true, .firingTiles = {{E2_X, 0}}, .cost = COST_TANK});
                    auto rfCross = std::make_shared<ReplyFacts>(*cTankCross.replyFacts);
                    rfCross->tile = tfCross;
                    rfCross->shots.assign(tfCross->shooters.size(), ReplyShotBase{TANK_VS_TANK, TANK_VS_TANK, TANK_VS_TANK});
                    cTankCross.replyFacts = std::move(rfCross);
                }
                CandidateBundle cArty = makePosCand(1, {2, 1}, {2, 1}, COST_ARTY);
                {
                    auto tfArty = std::make_shared<ReplyTileFacts>();
                    tfArty->target = {2, 1};
                    tfArty->shooters.push_back(ReplyShooterFacts{
                        .slot = 0, .shooterIndex = 2, .tile = {E1_X, 1}, .dayStartHpSteps = UNIT_HP_STEPS,
                        .distance = 1, .live = true, .direct = true, .firingTiles = {{BRIDGE_X, 1}}, .cost = COST_TANK});
                    tfArty->shooters.push_back(ReplyShooterFacts{
                        .slot = 1, .shooterIndex = 3, .tile = {E2_X, 1}, .dayStartHpSteps = UNIT_HP_STEPS,
                        .distance = 1, .live = true, .direct = true, .firingTiles = {{BRIDGE_X, 1}}, .cost = COST_TANK});
                    auto rfArty = std::make_shared<ReplyFacts>(*cArty.replyFacts);
                    rfArty->tile = tfArty;
                    rfArty->shots.assign(tfArty->shooters.size(), ReplyShotBase{TANK_VS_ARTY, TANK_VS_ARTY, 0.0});
                    cArty.replyFacts = std::move(rfArty);
                }
                const auto built = buildProb(
                    7790U, {{ID_FT, {2, 0}}, {ID_FA, {2, 1}}, {ID_ET1, {E1_X, 1}}, {ID_ET2, {E2_X, 1}}},
                    {{0, ID_FT, {cTankPlug, cTankCross}}, {1, ID_FA, {cArty}}}, {NO_STOCK_ROW, NO_STOCK_ROW});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                const UnifiedTeamScore scPlug = ev.evaluate(std::array<int, 2>{0, 0});
                const UnifiedTeamScore scCross = ev.evaluate(std::array<int, 2>{1, 0});
                const std::string lgMsg = "v5.15(Law G): Bridge Chokepoint Puzzle prefers plugging bridge with Tank+Arty over crossing [plug=" +
                    std::to_string(scPlug.worstEconomicValue) + "(mat=" + std::to_string(scPlug.realizedMaterial) + ",cov=" + std::to_string(scPlug.forwardCoverage) + ")" +
                    " cross=" + std::to_string(scCross.worstEconomicValue) + "(mat=" + std::to_string(scCross.realizedMaterial) + ",cov=" + std::to_string(scCross.forwardCoverage) + ")]";
                expect(scPlug.valid && scCross.valid && scPlug.worstEconomicValue > scCross.worstEconomicValue, lgMsg.c_str());
            }
        }

        void testV515ForwardAndChokeLaws(ExpectFn expect)
        {
            // Law H (v5.15-wingman-and-pullback): Boxed-in covered target stays covered (pbPen >= staticCover) and distant backfield ally cannot clone as free cover-killer.
            {
                static constexpr int W = 12, H = 1, ATT_X = 2, TGT_X = 9, COV_X = 11;
                static constexpr qint32 ID_ATT = 7801, ID_BACK = 7802, ID_TGT = 7803, ID_COV = 7804;
                static constexpr double HIT_DMG = 60.0, COV_DMG = 105.0, BACK_DMG = 105.0;
                // H1: Boxed-in TGT (impassable wall at x=10, ATT approaches x=8 from x=2 in 2 turns, COV indirect at x=11 covers x=8).
                auto evalLawH = [&](std::uint64_t sess, bool withBackfieldWingman) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int x, int) { return x == 10 ? IMPASSABLE_COST : 1; })};
                    std::vector<CombatPawn> pawns{
                        makePawn(ID_ATT, {ATT_X, 0}, MP_TANK, COST_TANK, false, false, 0, 0),
                    };
                    std::vector<KnownUnit> ku{
                        makeKnown({ATT_X, 0}, 0, MP_TANK, 1, 1, true, true, false),
                    };
                    std::vector<KnownUnitLink> links{{ID_ATT, {ATT_X, 0}}};
                    std::vector<AssignmentActor> actors{{0, ID_ATT, {makePosCand(0, {ATT_X, 0}, {ATT_X, 0}, COST_TANK)}}};
                    std::vector<std::int32_t> stockRows{NO_STOCK_ROW};
                    int tgtKi = 1;
                    int covKi = 2;
                    if (withBackfieldWingman)
                    {
                        pawns.push_back(makePawn(ID_BACK, {0, 0}, MP_TANK, COST_TANK, false, false, 0, 0));
                        ku.push_back(makeKnown({0, 0}, 0, MP_TANK, 1, 1, true, true, false));
                        links.push_back({ID_BACK, {0, 0}});
                        actors.push_back({1, ID_BACK, {makePosCand(1, {0, 0}, {0, 0}, COST_TANK)}});
                        stockRows.push_back(NO_STOCK_ROW);
                        tgtKi = 2;
                        covKi = 3;
                    }
                    pawns.push_back(makePawn(ID_TGT, {TGT_X, 0}, MP_TANK, COST_TANK, true, false, 0, 0));
                    pawns.push_back(makePawn(ID_COV, {COV_X, 0}, 0, COST_ARTY, true, false, 0, 0));
                    ku.push_back(makeKnown({TGT_X, 0}, 1, MP_TANK, 0, 0, false, false, false));
                    ku.push_back(makeKnown({COV_X, 0}, 1, 0, ARTY_MIN_R, ARTY_MAX_R, true, false, false));
                    links.push_back({ID_TGT, {TGT_X, 0}});
                    links.push_back({ID_COV, {COV_X, 0}});
                    loc->units = std::move(pawns);
                    loc->weapon = [tgtKi, covKi, withBackfieldWingman](int a, int d, int dist) {
                        if (a == 0 && d == tgtKi && dist == 1) return HIT_DMG;
                        if (a == covKi && d == 0 && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R) return COV_DMG;
                        if (withBackfieldWingman && a == 1 && d == covKi && dist == 1) return BACK_DMG;
                        return 0.0;
                    };
                    const auto k = BattlefieldKnowledge::forTest(W, H, ku);
                    const auto built = buildProb(sess, links, actors, stockRows);
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const UnifiedTeamScore sc = withBackfieldWingman
                        ? ev.evaluate(std::array<int, 2>{0, 0})
                        : ev.evaluate(std::array<int, 1>{0});
                    return sc.valid ? sc.forwardCoverage : -1;
                };
                const MilliFunds covBoxed = evalLawH(7800U, false);
                const MilliFunds covWithBack = evalLawH(7802U, true);
                const std::string lhMsg = "v5.15(Law H): boxed-in covered target stays deterred (0) and backfield ally cannot erase cover [boxed=" +
                    std::to_string(covBoxed) + " withBack=" + std::to_string(covWithBack) + "]";
                expect(covBoxed == 0 && covWithBack == 0, lhMsg.c_str());
            }
            // Law I (v5.15-e0flee-cover-mirror): Covered enemy unit is not falsely teleported by E0 flee and V(swap) == -V holds.
            {
                static constexpr int W = 12, H = 1, F_X = 3, E_TGT_X = 5, E_COV_X = 6;
                static constexpr qint32 ID_F = 7811, ID_ET = 7812, ID_EC = 7813;
                static constexpr double HIT_DMG = 60.0, COV_DMG = 95.0;
                auto evalMirror = [&](std::uint64_t sess, bool swapSides) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    const auto mx = [&](int x) { return swapSides ? (W - 1 - x) : x; };
                    loc->units = {
                        makePawn(ID_F, {mx(F_X), 0}, MP_TANK, COST_TANK, swapSides, false, 0, 0),
                        makePawn(ID_ET, {mx(E_TGT_X), 0}, MP_TANK, COST_TANK, !swapSides, false, 0, 0),
                        makePawn(ID_EC, {mx(E_COV_X), 0}, MP_TANK, COST_TANK, !swapSides, false, 0, 0),
                    };
                    loc->weapon = [](int a, int d, int dist) {
                        if (dist != 1) return 0.0;
                        if (a == 0 && (d == 1 || d == 2)) return HIT_DMG;
                        if ((a == 1 || a == 2) && d == 0) return COV_DMG;
                        return 0.0;
                    };
                    const auto k = BattlefieldKnowledge::forTest(W, H, {
                        makeKnown({mx(F_X), 0}, swapSides ? 1 : 0, MP_TANK, 1, 1, true, true, false),
                        makeKnown({mx(E_TGT_X), 0}, swapSides ? 0 : 1, MP_TANK, 1, 1, true, true, false),
                        makeKnown({mx(E_COV_X), 0}, swapSides ? 0 : 1, MP_TANK, 1, 1, true, true, false)});
                    std::vector<AssignmentActor> actors;
                    std::vector<std::int32_t> stockRows;
                    if (!swapSides)
                    {
                        actors.push_back({0, ID_F, {makePosCand(0, {mx(F_X), 0}, {mx(F_X), 0}, COST_TANK)}});
                        stockRows.push_back(NO_STOCK_ROW);
                    }
                    else
                    {
                        actors.push_back({1, ID_ET, {makePosCand(1, {mx(E_TGT_X), 0}, {mx(E_TGT_X), 0}, COST_TANK)}});
                        actors.push_back({2, ID_EC, {makePosCand(2, {mx(E_COV_X), 0}, {mx(E_COV_X), 0}, COST_TANK)}});
                        stockRows.push_back(NO_STOCK_ROW);
                        stockRows.push_back(NO_STOCK_ROW);
                    }
                    const auto built = buildProb(
                        sess, {{ID_F, {mx(F_X), 0}}, {ID_ET, {mx(E_TGT_X), 0}}, {ID_EC, {mx(E_COV_X), 0}}},
                        std::move(actors), stockRows);
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const UnifiedTeamScore sc = swapSides
                        ? ev.evaluate(std::array<int, 2>{0, 0})
                        : ev.evaluate(std::array<int, 1>{0});
                    return sc.valid ? sc.forwardCoverage : 0;
                };
                const MilliFunds vNorm = evalMirror(7810U, false);
                const MilliFunds vSwap = evalMirror(7812U, true);
                const std::string liMsg = "v5.15(Law I): covered enemy stays put under E0 flee (vNorm < 0) and exact mirror symmetry V(swap) == -V [vNorm=" +
                    std::to_string(vNorm) + " vSwap=" + std::to_string(vSwap) + "]";
                expect(vNorm < 0 && vSwap == -vNorm, liMsg.c_str());
            }
            // Law J (v5.15-f1-cover-and-parity): 2 simultaneous F1 attackers overwhelm 1 cover defender via Dinic, and cover-killed F1 attacker cannot shoot in Pass-2.
            {
                static constexpr int W = 8, H = 3;
                static constexpr qint32 ID_A1 = 7821, ID_A2 = 7822, ID_E1 = 7823, ID_E2 = 7824, ID_ECOV = 7825;
                static constexpr double ATT_DMG = 100.0, COV_DMG = 105.0;
                // J1: 2 F1 attackers vs 2 targets covered by 1 shared cover defender -> each deterred solo, together positive.
                auto evalJ1 = [&](std::uint64_t sess, int attCount) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    std::vector<CombatPawn> pawns;
                    std::vector<KnownUnit> ku;
                    std::vector<KnownUnitLink> links;
                    std::vector<AssignmentActor> actors;
                    std::vector<std::int32_t> stockRows;
                    pawns.push_back(makePawn(ID_A1, {0, 0}, MP_TANK, COST_TANK, false, false, 0, 0));
                    ku.push_back(makeKnown({0, 0}, 0, MP_TANK, 1, 1, true, true, false));
                    links.push_back({ID_A1, {0, 0}});
                    actors.push_back({0, ID_A1, {makePosCand(0, {0, 0}, {0, 0}, COST_TANK)}});
                    stockRows.push_back(NO_STOCK_ROW);
                    if (attCount == 2)
                    {
                        pawns.push_back(makePawn(ID_A2, {0, 2}, MP_TANK, COST_TANK, false, false, 0, 0));
                        ku.push_back(makeKnown({0, 2}, 0, MP_TANK, 1, 1, true, true, false));
                        links.push_back({ID_A2, {0, 2}});
                        actors.push_back({1, ID_A2, {makePosCand(1, {0, 2}, {0, 2}, COST_TANK)}});
                        stockRows.push_back(NO_STOCK_ROW);
                    }
                    const int e1Ki = attCount;
                    const int e2Ki = attCount + 1;
                    const int covKi = attCount + 2;
                    pawns.push_back(makePawn(ID_E1, {2, 0}, 0, COST_TANK, true, false, 0, 0));
                    pawns.push_back(makePawn(ID_E2, {2, 2}, 0, COST_TANK, true, false, 0, 0));
                    pawns.push_back(makePawn(ID_ECOV, {4, 1}, 0, COST_TANK, true, false, 0, 0));
                    ku.push_back(makeKnown({2, 0}, 1, 0, 0, 0, false, false, false));
                    ku.push_back(makeKnown({2, 2}, 1, 0, 0, 0, false, false, false));
                    ku.push_back(makeKnown({4, 1}, 1, 0, 2, 4, true, false, false));
                    links.push_back({ID_E1, {2, 0}});
                    links.push_back({ID_E2, {2, 2}});
                    links.push_back({ID_ECOV, {4, 1}});
                    loc->units = std::move(pawns);
                    loc->weapon = [attCount, e1Ki, e2Ki, covKi](int a, int d, int dist) {
                        if (a == 0 && d == e1Ki && dist == 1) return ATT_DMG;
                        if (attCount == 2 && a == 1 && d == e2Ki && dist == 1) return ATT_DMG;
                        if (a == covKi && d < attCount && dist >= 2 && dist <= 4) return COV_DMG;
                        return 0.0;
                    };
                    const auto k = BattlefieldKnowledge::forTest(W, H, ku);
                    const auto built = buildProb(sess, links, actors, stockRows);
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const UnifiedTeamScore sc = attCount == 2
                        ? ev.evaluate(std::array<int, 2>{0, 0})
                        : ev.evaluate(std::array<int, 1>{0});
                    return sc.valid ? sc.forwardCoverage : -1;
                };
                // J2: F1 attacker killed by F1 cover cannot reincarnate at full HP to hit distant second enemy in Pass-2.
                static constexpr MilliFunds COST_MD = 16'000'000;
                static constexpr double KILL_DMG_J = 105.0;
                auto locJ2 = std::make_shared<CombatTerrain>();
                locJ2->width = 10; locJ2->height = 1;
                locJ2->grids = {makeGrid(10, 1, [](int, int) { return 1; })};
                locJ2->units = {
                    makePawn(ID_A1, {1, 0}, MP_TANK, COST_ARTY, false, false, 0, 0),
                    makePawn(ID_E1, {2, 0}, 0, COST_MD, true, false, 0, 0),
                    makePawn(ID_ECOV, {3, 0}, MP_TANK, COST_TANK, true, false, 0, 0),
                    makePawn(ID_E2, {9, 0}, 0, COST_MD, true, false, 0, 0),
                };
                locJ2->weapon = [](int a, int d, int dist) {
                    if (dist != 1) return 0.0;
                    if (a == 0 && (d == 1 || d == 3)) return KILL_DMG_J;
                    if (a == 2 && d == 0) return KILL_DMG_J;
                    return 0.0;
                };
                const auto kJ2 = BattlefieldKnowledge::forTest(10, 1, {
                    makeKnown({1, 0}, 0, MP_TANK, 1, 1, true, true, false),
                    makeKnown({2, 0}, 1, 0, 0, 0, false, false, false),
                    makeKnown({3, 0}, 1, MP_TANK, 1, 1, true, true, false),
                    makeKnown({9, 0}, 1, 0, 0, 0, false, false, false)});
                const auto builtJ2 = buildProb(
                    7826U, {{ID_A1, {1, 0}}, {ID_E1, {2, 0}}, {ID_ECOV, {3, 0}}, {ID_E2, {9, 0}}},
                    {{0, ID_A1, {makePosCand(0, {1, 0}, {1, 0}, COST_ARTY)}}}, {NO_STOCK_ROW});
                std::int64_t workJ2 = TEST_WORK; locJ2->workLeft = &workJ2; const ReplyBoard boardJ2 = mkBoard(10, 1, locJ2);
                UnifiedTeamEvaluator evJ2(*builtJ2.problem, kJ2, makeEmptyField(10), {}, *locJ2, boardJ2, 1, workJ2, neutralHqFn(), zeroSlotsFn());
                const UnifiedTeamScore scJ2 = evJ2.evaluate(std::array<int, 1>{0});
                const MilliFunds f1Solo = evalJ1(7820U, 1);
                const MilliFunds f1Wave = evalJ1(7822U, 2);
                const MilliFunds maxSingleF1Net = ((COST_MD - COST_ARTY) * (HORIZON_STD - 1)) / HORIZON_STD;
                const std::string ljMsg = "v5.15(Law J): 2v1 F1 overwhelms 1 shared cover via Dinic and F1-cover-killed shooter gets 0 Pass-2 [solo=" +
                    std::to_string(f1Solo) + " wave=" + std::to_string(f1Wave) + " j2=" + std::to_string(scJ2.forwardCoverage) + "]";
                expect(f1Solo <= 0 && f1Wave > 0 && scJ2.valid && scJ2.forwardCoverage <= maxSingleF1Net, ljMsg.c_str());
            }
            // Law K (v5.15-turn0-choke-travel): Turn-0 opposing body blocks activation==1 transit without forming an eternal multi-turn wall.
            {
                static constexpr int W = 8, H = 1, HQ_CLOSE_X = 3, HQ_FAR_X = 6, BODY_X = 2;
                static constexpr qint32 ID_F = 7831, ID_ECAP = 7832;
                auto evalChoke = [&](std::uint64_t sess, int hqX, bool placeBlocker) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    auto pF = makePawn(ID_F, {placeBlocker ? BODY_X : (W - 1), 0}, 0, COST_TANK, false, false, 0, 0);
                    pF.hasNativeWeapon = false;
                    auto pE = makePawn(ID_ECAP, {0, 0}, MP_INF, COST_INF, true, false, 0, 0);
                    pE.capper = true; pE.hasNativeWeapon = false;
                    loc->units = {pF, pE};
                    loc->weapon = [](int, int, int) { return 0.0; };
                    KnownUnit kF = makeKnown({placeBlocker ? BODY_X : (W - 1), 0}, 0, 0, 0, 0, false, false, false);
                    KnownUnit kE = makeKnown({0, 0}, 1, MP_INF, 0, 0, false, false, false);
                    kE.canCapture = true; kE.captureRate = CAP_FULL;
                    const auto k = BattlefieldKnowledge::forTest(W, H, {kF, kE});
                    const std::vector<PropertyFacts> props{makeProp(hqX, 0, 0, false, ObjectiveKind::Headquarters)};
                    const auto built = buildProb(
                        sess, {{ID_F, {placeBlocker ? BODY_X : (W - 1), 0}}, {ID_ECAP, {0, 0}}},
                        {{0, ID_F, {makePosCand(0, {placeBlocker ? BODY_X : (W - 1), 0}, {placeBlocker ? BODY_X : (W - 1), 0}, COST_TANK)}}},
                        {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W), props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const UnifiedTeamScore sc = ev.evaluate(std::array<int, 1>{0});
                    return sc.valid ? sc.ownCaptureRisk : -1;
                };
                const MilliFunds closeOpen = evalChoke(7830U, HQ_CLOSE_X, false);
                const MilliFunds closeBlocked = evalChoke(7832U, HQ_CLOSE_X, true);
                const MilliFunds farBlocked = evalChoke(7834U, HQ_FAR_X, true);
                const std::string lkMsg = "v5.15(Law K): Turn-0 body delays activation==1 capture without eternal wall [closeOpen=" +
                    std::to_string(closeOpen) + " closeBlk=" + std::to_string(closeBlocked) + " farBlk=" + std::to_string(farBlocked) + "]";
                expect(closeOpen > 0 && closeBlocked > 0 && closeBlocked < closeOpen && farBlocked > 0, lkMsg.c_str());
            }
            // Law L (v5.15-evac-overmatch-cap): Safe backfield Mech earns 0 evac save, too-late threat (ovTurn<=tLoad) earns 0, and overmatched evacuation (tLoad<ovTurn) earns bounded positive save <= COST_MECH.
            {
                static constexpr int W = 15, H = 1, MECH_X = 6, LDR_X = 7, SEA_MAX_X = 10, CITY_X = 13, EN_FT2_X = 0, EN_FT1_X = 1, MP_MECH = 2, MP_SLOW_EN = 4;
                static constexpr qint32 ID_MECH = 7841, ID_LDR = 7842, ID_ETANK = 7843;
                static constexpr MilliFunds COST_MECH = 3'000'000;
                static constexpr double KILL_DMG_L = 120.0;
                auto evalEvacIsland = [&](std::uint64_t sess, int enemyX) -> MilliFunds {
                    const bool withThreat = enemyX >= 0;
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    loc->grids = {
                        makeGrid(W, H, [](int x, int) { return (x <= LDR_X || x >= SEA_MAX_X) ? 1 : -1; }),
                        makeGrid(W, H, [](int x, int) { return (x >= LDR_X && x <= SEA_MAX_X) ? 1 : -1; }),
                    };
                    auto pM = makePawn(ID_MECH, {MECH_X, 0}, MP_MECH, COST_MECH, false, false, 0, 0);
                    pM.capper = true; pM.hasNativeWeapon = false;
                    auto pL = makePawn(ID_LDR, {LDR_X, 0}, MP_TANK, COST_LANDER, false, false, 1, 1);
                    pL.hasNativeWeapon = false; pL.transportCapacity = true; pL.loadingPlace = 1;
                    pL.compatiblePassengerKis = {0};
                    loc->units = {pM, pL};
                    if (withThreat)
                        loc->units.push_back(makePawn(ID_ETANK, {enemyX, 0}, MP_SLOW_EN, COST_TANK, true, false, 0, 0));
                    loc->transportUnloadTerrainMask[1] = std::vector<std::uint8_t>(static_cast<std::size_t>(W * H), 1);
                    loc->weapon = [withThreat](int a, int d, int dist) {
                        if (withThreat && a == 2 && d == 0 && dist == 1)
                            return KILL_DMG_L;
                        return 0.0;
                    };
                    KnownUnit kM = makeKnown({MECH_X, 0}, 0, MP_MECH, 0, 0, false, false, false);
                    kM.canCapture = true; kM.captureRate = CAP_FULL;
                    KnownUnit kL = makeKnown({LDR_X, 0}, 0, MP_TANK, 0, 0, false, false, false);
                    std::vector<KnownUnit> knowns{kM, kL};
                    std::vector<KnownUnitLink> links{{ID_MECH, {MECH_X, 0}}, {ID_LDR, {LDR_X, 0}}};
                    if (withThreat)
                    {
                        knowns.push_back(makeKnown({enemyX, 0}, 1, MP_SLOW_EN, 1, 1, true, true, false));
                        links.push_back({ID_ETANK, {enemyX, 0}});
                    }
                    const auto k = BattlefieldKnowledge::forTest(W, H, knowns);
                    const std::vector<PropertyFacts> props{makeProp(CITY_X, 0, NO_OWNER)};
                    const auto field = PropertyStockDiagnosticFixture::line({
                        .width = W, .horizon = HORIZON_STD, .points = CAP_POINTS, .rate = CAP_FULL,
                        .movementPoints = MP_INF, .rowX = 0, .carried = 0,
                        .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                        .columns = {{.x = CITY_X, .income = INC_CITY, .owner = OwnerSign::Neutral}}});
                    const auto built = buildProb(
                        sess, links,
                        {{0, ID_MECH, {makePosCand(0, {MECH_X, 0}, {MECH_X, 0}, COST_MECH)}},
                         {1, ID_LDR, {makePosCand(1, {LDR_X, 0}, {LDR_X, 0}, COST_LANDER)}}},
                        {NO_STOCK_ROW, NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const UnifiedTeamScore sc = ev.evaluate(std::array<int, 2>{0, 0});
                    return sc.valid ? sc.transportValue : -1;
                };
                const MilliFunds safeIslandVal = evalEvacIsland(7840U, -1);
                const MilliFunds tooLateVal = evalEvacIsland(7841U, EN_FT1_X);
                const MilliFunds doomedIslandVal = evalEvacIsland(7842U, EN_FT2_X);
                const MilliFunds evacDelta = doomedIslandVal - safeIslandVal;
                const std::string llMsg = "v5.15(Law L): evac save is 0 when safe or too late (ovTurn<=tLoad) and bounded positive (<=COST_MECH) when overmatched [safe=" +
                    std::to_string(safeIslandVal) + " late=" + std::to_string(tooLateVal) +
                    " doomed=" + std::to_string(doomedIslandVal) + " delta=" + std::to_string(evacDelta) + "]";
                expect(safeIslandVal > 0 && tooLateVal == safeIslandVal && evacDelta > 0 && evacDelta <= COST_MECH, llMsg.c_str());
            }
            // Law M (v5.15-terrain-turnstepped-speed-evasion + v5.15-subordinate-indirect-screen): Cornered faster target is caught on 12x1 (armed or unarmed), open-field faster target escapes on 24x1; road geodesic beats indirect screen.
            {
                static constexpr int W = 12, W_OPEN = 24, H = 5, EN_X = 9, MP_RECON = 8, SCR_X = 1, ARTY_X = 2, ADV_X = 4, BACK_X = 0, ROW_Y = 2;
                static constexpr qint32 ID_ARTY = 7851, ID_EN = 7852, ID_SCR = 7853;
                static constexpr MilliFunds COST_RECON = 4'000'000, COST_APC = 5'000'000;
                static constexpr double ARTY_DMG_M = 80.0;
                auto evalEvasion = [&](std::uint64_t sess, int mapW, bool enemyArmed) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = mapW; loc->height = 1;
                    loc->grids = {makeGrid(mapW, 1, [](int, int) { return 1; })};
                    auto pA = makePawn(ID_ARTY, {0, 0}, MP_ARTY, COST_ARTY, false, false, 0, 0);
                    auto pE = makePawn(ID_EN, {EN_X, 0}, MP_RECON, COST_RECON, true, false, 0, 0);
                    pE.hasNativeWeapon = enemyArmed;
                    loc->units = {pA, pE};
                    loc->weapon = [](int a, int d, int dist) {
                        if (a == 0 && d == 1 && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R)
                            return ARTY_DMG_M;
                        return 0.0;
                    };
                    const auto k = BattlefieldKnowledge::forTest(mapW, 1, {
                        makeKnown({0, 0}, 0, MP_ARTY, ARTY_MIN_R, ARTY_MAX_R, true, false, false),
                        makeKnown({EN_X, 0}, 1, MP_RECON, enemyArmed ? 1 : 0, enemyArmed ? 1 : 0, enemyArmed, enemyArmed, false)});
                    const auto built = buildProb(
                        sess, {{ID_ARTY, {0, 0}}, {ID_EN, {EN_X, 0}}},
                        {{0, ID_ARTY, {makePosCand(0, {0, 0}, {0, 0}, COST_ARTY)}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(mapW, 1, loc);
                    UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(mapW), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const UnifiedTeamScore sc = ev.evaluate(std::array<int, 1>{0});
                    return sc.valid ? sc.forwardCoverage : -1;
                };
                const MilliFunds cornerArmed = evalEvasion(7850U, W, true);
                const MilliFunds cornerUnarmed = evalEvasion(7852U, W, false);
                const MilliFunds openArmed = evalEvasion(7856U, W_OPEN, true);
                const MilliFunds openUnarmed = evalEvasion(7858U, W_OPEN, false);

                // Road-first tie-break: advancing Artillery east strictly beats retreating behind a screener when econ ties.
                auto locTie = std::make_shared<CombatTerrain>();
                locTie->width = W; locTie->height = H;
                locTie->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                auto pArty = makePawn(ID_ARTY, {ARTY_X, ROW_Y}, MP_ARTY, COST_ARTY, false, false, 0, 0);
                auto pScr = makePawn(ID_SCR, {SCR_X, ROW_Y}, 0, COST_APC, false, false, 0, 0);
                pScr.hasNativeWeapon = false;
                auto pEn = makePawn(ID_EN, {W - 1, ROW_Y}, 0, COST_TANK, true, false, 0, 0);
                pEn.hasNativeWeapon = false;
                locTie->units = {pArty, pScr, pEn};
                locTie->weapon = [](int, int, int) { return 0.0; };
                const auto kTie = BattlefieldKnowledge::forTest(W, H, {
                    makeKnown({ARTY_X, ROW_Y}, 0, MP_ARTY, ARTY_MIN_R, ARTY_MAX_R, true, false, false),
                    makeKnown({SCR_X, ROW_Y}, 0, 0, 0, 0, false, false, false),
                    makeKnown({W - 1, ROW_Y}, 1, 0, 0, 0, false, false, false)});
                const auto builtTie = buildProb(
                    7854U, {{ID_ARTY, {ARTY_X, ROW_Y}}, {ID_SCR, {SCR_X, ROW_Y}}, {ID_EN, {W - 1, ROW_Y}}},
                    {{0, ID_ARTY, {makePosCand(0, {ARTY_X, ROW_Y}, {BACK_X, ROW_Y}, COST_ARTY),
                                   makePosCand(0, {ARTY_X, ROW_Y}, {ADV_X, ROW_Y}, COST_ARTY)}},
                     {1, ID_SCR, {makePosCand(1, {SCR_X, ROW_Y}, {SCR_X, ROW_Y}, COST_APC)}}},
                    {NO_STOCK_ROW, NO_STOCK_ROW});
                std::int64_t workTie = TEST_WORK; locTie->workLeft = &workTie; const ReplyBoard boardTie = mkBoard(W, H, locTie);
                UnifiedTeamEvaluator evTie(*builtTie.problem, kTie, makeEmptyField(W), {}, *locTie, boardTie, 1, workTie, neutralHqFn(), zeroSlotsFn());
                const UnifiedTeamScore backSc = evTie.evaluate(std::array<int, 2>{0, 0});
                const UnifiedTeamScore advSc = evTie.evaluate(std::array<int, 2>{1, 0});
                const std::string lmMsg = "v5.15(Law M): cornered 12x1 caught, open 24x1 escapes (armed/unarmed), and geodesic beats screen [cA=" +
                    std::to_string(cornerArmed) + " cU=" + std::to_string(cornerUnarmed) +
                    " oA=" + std::to_string(openArmed) + " oU=" + std::to_string(openUnarmed) +
                    " advGeo=" + std::to_string(advSc.geodesicProgress) + " backGeo=" + std::to_string(backSc.geodesicProgress) + "]";
                expect(cornerArmed > 0 && cornerUnarmed == cornerArmed && openArmed == 0 && openUnarmed == 0 &&
                       backSc.valid && advSc.valid &&
                       advSc.geodesicProgress > backSc.geodesicProgress && advSc.strictlyBetterThan(backSc), lmMsg.c_str());
            }
            // Law N (v5.15-pass2-causal-cover-budget): Multi-turn ft>=2 cover scales with strike turn while ft==1 stays strict.
            {
                static constexpr int W = 14, H = 3, TGT_X = 10, EN_FT2_X = 0, EN_FT1_X = 3, HT_NEAR_X = 10, HT_FAR_X = 13;
                static constexpr qint32 ID_TGT = 7861, ID_HT = 7862, ID_ETANK = 7863;
                static constexpr double KILL_DMG_N = 120.0;
                auto evalCausalCover = [&](std::uint64_t sess, int enemyX, int htX) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    auto pTgt = makePawn(ID_TGT, {TGT_X, 0}, 0, COST_TANK, false, false, 0, 0);
                    pTgt.hasNativeWeapon = false;
                    auto pHt = makePawn(ID_HT, {htX, 2}, MP_HTANK, COST_HTANK, false, false, 0, 0);
                    auto pEn = makePawn(ID_ETANK, {enemyX, 0}, MP_TANK, COST_TANK, true, false, 0, 0);
                    loc->units = {pTgt, pHt, pEn};
                    loc->weapon = [](int a, int d, int dist) {
                        if (dist != 1)
                            return 0.0;
                        if (a == 2 && d == 0)
                            return KILL_DMG_N;
                        if (a == 1 && d == 2)
                            return KILL_DMG_N;
                        return 0.0;
                    };
                    const auto k = BattlefieldKnowledge::forTest(W, H, {
                        makeKnown({TGT_X, 0}, 0, 0, 0, 0, false, false, false),
                        makeKnown({htX, 2}, 0, MP_HTANK, 1, 1, true, true, false),
                        makeKnown({enemyX, 0}, 1, MP_TANK, 1, 1, true, true, false)});
                    const auto built = buildProb(
                        sess, {{ID_TGT, {TGT_X, 0}}, {ID_HT, {htX, 2}}, {ID_ETANK, {enemyX, 0}}},
                        {{0, ID_TGT, {makePosCand(0, {TGT_X, 0}, {TGT_X, 0}, COST_TANK)}},
                         {1, ID_HT, {makePosCand(1, {htX, 2}, {htX, 2}, COST_HTANK)}}},
                        {NO_STOCK_ROW, NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const UnifiedTeamScore sc = ev.evaluate(std::array<int, 2>{0, 0});
                    return sc.valid ? sc.forwardCoverage : -1;
                };
                const MilliFunds ft2Near = evalCausalCover(7860U, EN_FT2_X, HT_NEAR_X);
                const MilliFunds ft2Far = evalCausalCover(7862U, EN_FT2_X, HT_FAR_X);
                const MilliFunds ft1Near = evalCausalCover(7864U, EN_FT1_X, HT_NEAR_X);
                const MilliFunds ft1Far = evalCausalCover(7866U, EN_FT1_X, HT_FAR_X);
                const std::string lnMsg = "v5.15(Law N): ft==2 cover allows 2-move reach without cliff while ft==1 stays 1-move strict [ft2N=" +
                    std::to_string(ft2Near) + " ft2F=" + std::to_string(ft2Far) +
                    " ft1N=" + std::to_string(ft1Near) + " ft1F=" + std::to_string(ft1Far) + "]";
                expect(ft2Near == ft2Far && ft1Near > ft1Far, lnMsg.c_str());
            }
            // Law O (v5.15-loaded-transport-kill-and-cap-cascade): Lethal kill on loaded transport credits hull + cargo symmetrically; non-lethal chip credits 0 cargo.
            {
                static constexpr int W = 5, H = 1, EN_X = 2;
                static constexpr qint32 ID_U0 = 7871, ID_U1 = 7872;
                static constexpr MilliFunds COST_APC_O = 5'000'000, COST_CARGO_O = 8'000'000;
                static constexpr double KILL_DMG_O = 120.0, CHIP_DMG_O = 30.0;
                auto evalCargoFwd = [&](std::uint64_t sess, bool enemyIsTarget, double dmg, MilliFunds cargo) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    auto pAtt = makePawn(ID_U0, {enemyIsTarget ? 0 : EN_X, 0}, MP_TANK, COST_TANK, !enemyIsTarget, false, 0, 0);
                    auto pTr = makePawn(ID_U1, {enemyIsTarget ? EN_X : 0, 0}, 0, COST_APC_O, enemyIsTarget, false, 0, 0);
                    pTr.hasNativeWeapon = false; pTr.transportCapacity = true; pTr.loadingPlace = 1;
                    pTr.loadedCargoCost = cargo; pTr.loadedUnitCount = cargo > 0 ? 1 : 0;
                    loc->units = enemyIsTarget ? std::vector<CombatPawn>{pAtt, pTr} : std::vector<CombatPawn>{pTr, pAtt};
                    loc->weapon = [enemyIsTarget, dmg](int a, int d, int dist) {
                        const int attIdx = enemyIsTarget ? 0 : 1;
                        const int defIdx = enemyIsTarget ? 1 : 0;
                        return (a == attIdx && d == defIdx && dist == 1) ? dmg : 0.0;
                    };
                    KnownUnit kAtt = makeKnown({enemyIsTarget ? 0 : EN_X, 0}, enemyIsTarget ? 0 : 1, MP_TANK, 1, 1, true, true, false);
                    KnownUnit kTr = makeKnown({enemyIsTarget ? EN_X : 0, 0}, enemyIsTarget ? 1 : 0, 0, 0, 0, false, false, false);
                    const auto k = BattlefieldKnowledge::forTest(
                        W, H, enemyIsTarget ? std::vector<KnownUnit>{kAtt, kTr} : std::vector<KnownUnit>{kTr, kAtt});
                    const qint32 fId = enemyIsTarget ? ID_U0 : ID_U1;
                    const MilliFunds fCost = enemyIsTarget ? COST_TANK : COST_APC_O;
                    const std::vector<KnownUnitLink> links = enemyIsTarget
                        ? std::vector<KnownUnitLink>{{ID_U0, {0, 0}}, {ID_U1, {EN_X, 0}}}
                        : std::vector<KnownUnitLink>{{ID_U1, {0, 0}}, {ID_U0, {EN_X, 0}}};
                    const auto built = buildProb(
                        sess, links,
                        {{0, fId, {makePosCand(0, {0, 0}, {0, 0}, fCost)}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const UnifiedTeamScore sc = ev.evaluate(std::array<int, 1>{0});
                    return sc.valid ? sc.forwardCoverage : -1;
                };
                const MilliFunds lethalLoaded = evalCargoFwd(7870U, true, KILL_DMG_O, COST_CARGO_O);
                const MilliFunds lethalEmpty = evalCargoFwd(7872U, true, KILL_DMG_O, 0);
                const MilliFunds chipLoaded = evalCargoFwd(7874U, true, CHIP_DMG_O, COST_CARGO_O);
                const MilliFunds chipEmpty = evalCargoFwd(7876U, true, CHIP_DMG_O, 0);
                const MilliFunds mirrorLoaded = evalCargoFwd(7878U, false, KILL_DMG_O, COST_CARGO_O);
                const MilliFunds mirrorEmpty = evalCargoFwd(7880U, false, KILL_DMG_O, 0);
                const MilliFunds expectedCargoDelta = (COST_CARGO_O * (HORIZON_STD - 1)) / HORIZON_STD;
                const MilliFunds chipRoundingTol = COST_CARGO_O / (UNIT_HP_STEPS * UNIT_HP_STEPS);
                const std::string loMsg = "v5.15(Law O): loaded transport lethal kill credits hull+cargo symmetrically while chip credits 0 cargo [lLoad=" +
                    std::to_string(lethalLoaded) + " lEmp=" + std::to_string(lethalEmpty) +
                    " cLoad=" + std::to_string(chipLoaded) + " cEmp=" + std::to_string(chipEmpty) +
                    " mLoad=" + std::to_string(mirrorLoaded) + " mEmp=" + std::to_string(mirrorEmpty) + "]";
                expect(lethalLoaded - lethalEmpty == expectedCargoDelta &&
                       std::abs(chipLoaded - chipEmpty) < chipRoundingTol &&
                       mirrorEmpty - mirrorLoaded == expectedCargoDelta, loMsg.c_str());
            }
            // Law P (v5.15-ground-fuel-and-multiturn-repair): Ground fuel stranding prices immobilization loss, APC rescue reduces it, and healthy cityless units pay 0.
            {
                static constexpr int W = 12, H = 1, HT_DEST_X = 3, APC_NEAR_X = 4, APC_FAR_X = 11, FUEL_FULL = 50, FUEL_LOW = 3, FUEL_APC = 70;
                static constexpr qint32 ID_HT = 7891, ID_APC = 7892;
                static constexpr MilliFunds COST_APC_P = 5'000'000;
                auto evalFuel = [&](std::uint64_t sess, int htFuel, int moveCost, bool withApc, int apcX) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    auto pHt = makePawn(ID_HT, {0, 0}, std::min(MP_HTANK, htFuel), COST_HTANK, false, false, 0, 0);
                    pHt.movementBeforeFuel = MP_HTANK; pHt.fuel = htFuel; pHt.maxFuel = FUEL_FULL; pHt.dailyFuelCost = 0;
                    std::vector<CombatPawn> pawns{pHt};
                    std::vector<KnownUnit> knowns{makeKnown({0, 0}, 0, std::min(MP_HTANK, htFuel), 1, 1, true, true, false)};
                    std::vector<KnownUnitLink> links{{ID_HT, {0, 0}}};
                    auto htCand = makePosCand(0, {0, 0}, {HT_DEST_X, 0}, COST_HTANK);
                    htCand.movementCost = moveCost; htCand.movementFuelCost = moveCost;
                    std::vector<AssignmentActor> actors{{0, ID_HT, {htCand}}};
                    std::vector<int> stockRows{NO_STOCK_ROW};
                    if (withApc)
                    {
                        auto pApc = makePawn(ID_APC, {apcX, 0}, MP_TANK, COST_APC_P, false, false, 0, 0);
                        pApc.hasNativeWeapon = false; pApc.supportsUnits = true; pApc.fuel = FUEL_APC; pApc.maxFuel = FUEL_APC; pApc.dailyFuelCost = 0;
                        pawns.push_back(pApc);
                        knowns.push_back(makeKnown({apcX, 0}, 0, MP_TANK, 0, 0, false, false, false));
                        links.push_back({ID_APC, {apcX, 0}});
                        actors.push_back({1, ID_APC, {makePosCand(1, {apcX, 0}, {apcX, 0}, COST_APC_P)}});
                        stockRows.push_back(NO_STOCK_ROW);
                    }
                    loc->units = std::move(pawns);
                    loc->weapon = [](int, int, int) { return 0.0; };
                    const auto k = BattlefieldKnowledge::forTest(W, H, knowns);
                    const auto built = buildProb(sess, links, actors, stockRows);
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const UnifiedTeamScore sc = withApc
                        ? ev.evaluate(std::array<int, 2>{0, 0})
                        : ev.evaluate(std::array<int, 1>{0});
                    return sc.valid ? sc.worstEconomicValue : std::numeric_limits<MilliFunds>::min();
                };
                const MilliFunds healthyCityless = evalFuel(7890U, FUEL_FULL, HT_DEST_X, false, 0);
                const MilliFunds strandedNoApc = evalFuel(7892U, FUEL_LOW, FUEL_LOW, false, 0);
                const MilliFunds apcFar = evalFuel(7894U, FUEL_LOW, FUEL_LOW, true, APC_FAR_X);
                const MilliFunds apcNear = evalFuel(7896U, FUEL_LOW, FUEL_LOW, true, APC_NEAR_X);
                const std::string lpMsg = "v5.15(Law P): ground fuel stranding penalized, APC rescue reduces loss by distance, healthy cityless pays 0 [healthy=" +
                    std::to_string(healthyCityless) + " stranded=" + std::to_string(strandedNoApc) +
                    " apcFar=" + std::to_string(apcFar) + " apcNear=" + std::to_string(apcNear) + "]";
                expect(healthyCityless == 0 && strandedNoApc < 0 && apcFar > strandedNoApc && apcNear > apcFar, lpMsg.c_str());
            }
            // Law Q (v5.15-ground-fuel-and-multiturn-repair): Heavily damaged unit values multi-turn dawn healing up to optimal HP and stops automatically when extra idle turn outweighs marginal 9->10 HP.
            {
                static constexpr int W = 10, H = 1, EN_X = 9, REP_STEPS_Q = 2, HP_3 = 3, HP_7 = 7, HP_9 = 9;
                static constexpr qint32 ID_HT_Q = 7901, ID_EN_Q = 7902;
                static constexpr MilliFunds FUNDS_Q = 20'000'000;
                auto evalDawnRepair = [&](std::uint64_t sess, int startHp, int startX) -> MilliFunds {
                    auto loc = std::make_shared<CombatTerrain>();
                    loc->width = W; loc->height = H; loc->observerFunds = FUNDS_Q;
                    loc->grids = {makeGrid(W, H, [](int, int) { return 1; })};
                    loc->repairStepsOnTerrain = [](int, TilePoint p) { return (p == TilePoint{0, 0}) ? REP_STEPS_Q : 0; };
                    loc->canRepairOnTerrain = [](int, TilePoint p) { return p == TilePoint{0, 0}; };
                    auto pHt = makePawn(ID_HT_Q, {startX, 0}, MP_HTANK, COST_HTANK, false, false, 0, 0);
                    pHt.realHp = static_cast<double>(startHp);
                    auto pEn = makePawn(ID_EN_Q, {EN_X, 0}, 0, COST_INF, true, false, 0, 0);
                    pEn.hasNativeWeapon = false;
                    loc->units = {pHt, pEn};
                    loc->weapon = [](int, int, int) { return 0.0; };
                    KnownUnit kHt = makeKnown({startX, 0}, 0, MP_HTANK, 1, 1, true, true, false);
                    kHt.hpRounded = startHp;
                    KnownUnit kEn = makeKnown({EN_X, 0}, 1, 0, 0, 0, false, false, false);
                    const auto k = BattlefieldKnowledge::forTest(W, H, {kHt, kEn});
                    PropertyFacts pad = makeProp(0, 0, 0);
                    pad.repairTypeMask = 1; pad.incomePerTurn = 0; pad.baseIncome = 0; pad.rawIncomePerTurn = 0;
                    const std::vector<PropertyFacts> props{pad};
                    CandidateBundle waitHt = makePosCand(0, {startX, 0}, {startX, 0}, COST_HTANK);
                    waitHt.actor.hpSteps = startHp;
                    auto rf = std::make_shared<ReplyFacts>(*waitHt.replyFacts);
                    rf->actorRealHp = static_cast<double>(startHp);
                    waitHt.replyFacts = std::move(rf);
                    const auto built = buildProb(
                        sess, {{ID_HT_Q, {startX, 0}}, {ID_EN_Q, {EN_X, 0}}},
                        {{0, ID_HT_Q, {waitHt}}}, {NO_STOCK_ROW});
                    std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W, H, loc);
                    UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W), props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                    const UnifiedTeamScore sc = ev.evaluate(std::array<int, 1>{0});
                    return sc.valid ? sc.worstEconomicValue : -1;
                };
                const MilliFunds singleTickCap = (COST_HTANK * REP_STEPS_Q) / UNIT_HP_STEPS;
                const MilliFunds hp3OnPad = evalDawnRepair(7900U, HP_3, 0);
                const MilliFunds hp7OnPad = evalDawnRepair(7902U, HP_7, 0);
                const MilliFunds hp3OneAway = evalDawnRepair(7904U, HP_3, 1);
                const MilliFunds hp9OneAway = evalDawnRepair(7906U, HP_9, 1);
                const std::string lqMsg = "v5.15(Law Q): multi-turn dawn repair exceeds 1-turn cap at 3 HP and stops before unprofitable 9->10 HP idle turn [hp3On=" +
                    std::to_string(hp3OnPad) + " hp7On=" + std::to_string(hp7OnPad) +
                    " hp3Off=" + std::to_string(hp3OneAway) + " hp9Off=" + std::to_string(hp9OneAway) + "]";
                expect(hp3OnPad > singleTickCap && hp7OnPad == singleTickCap &&
                       hp3OneAway > singleTickCap && hp9OneAway == 0, lqMsg.c_str());
            }
            // Law R (v5.15-prod-single-prop-capper-conserve): Multiple enemy cappers on one own HQ split earliest-tier stake evenly and strictly slower cappers receive $0.
            {
                static constexpr int W = 14, H = 2, PROD_H = 6, FAST_X = 3, SLOW_X = 11;
                static constexpr MilliFunds HQ_LOSS_R = 50'000'000, FUNDS_R = 8'000'000;
                static constexpr double KILL_INF_R = 110.0;
                auto runProdCap = [&](const std::vector<TilePoint> & enemyTiles, const std::vector<double> & tankDmgVsEnemy) -> MilliFunds {
                    ProductionModelInput inp;
                    inp.planWorkBudget = TEST_WORK;
                    inp.width = W; inp.height = H; inp.horizonTurns = PROD_H;
                    inp.currentFunds = FUNDS_R; inp.nextTurnIncome = INC_CITY;
                    inp.computeOwnSiteSurpluses = false;
                    inp.grids.push_back(makeGrid(W, H, [](int, int) { return 1; }));
                    ProductionUnitTemplate tank;
                    tank.unitId = QStringLiteral("LIGHT_TANK"); tank.cost = COST_TANK; tank.movementPoints = MP_TANK;
                    tank.gridId = 0; tank.hasWeapons = true; tank.canMoveAndFire = true; tank.minRange = 1; tank.maxRange = 1;
                    tank.baseDamageVsEnemy = tankDmgVsEnemy;
                    tank.returnDamageFromEnemy.assign(enemyTiles.size(), 0.0);
                    tank.enemyFirstStrikeVsMe.assign(enemyTiles.size(), 0.0);
                    tank.counterDamageWhenStruck.assign(enemyTiles.size(), 0.0);
                    inp.templates = {tank};
                    inp.sites.push_back({.tile = {1, 0}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"),
                                         .buildableTemplateIndices = {0}});
                    inp.ownProperties.push_back({.tile = {0, 0}, .captureLoss = HQ_LOSS_R, .isHq = true, .income = INC_CITY});
                    inp.ownStrategicLoss[{0, 0}] = HQ_LOSS_R;
                    for (std::size_t i = 0; i < enemyTiles.size(); ++i)
                    {
                        inp.enemies.push_back({.knowledgeUnitIndex = static_cast<int>(10 + i), .tile = enemyTiles[i], .gridId = 0,
                                               .replacementCost = COST_INF, .hp = UNIFIED_PROD_FULL_HP,
                                               .movementPoints = MP_INF, .minRange = 1, .maxRange = 1,
                                               .canMoveAndFire = true, .canCapture = true, .captureRate = CAP_FULL});
                    }
                    const std::array<TilePoint, 1> openSites{TilePoint{1, 0}};
                    const UnifiedProductionModel mdl(inp);
                    return mdl.planBuilds(openSites, FUNDS_R).todayUtility;
                };
                const MilliFunds oneFast = runProdCap({{FAST_X, 0}}, {KILL_INF_R});
                const MilliFunds twoTiedKillOne = runProdCap({{FAST_X, 0}, {FAST_X - 1, 1}}, {KILL_INF_R, 0.0});
                const MilliFunds fastPlusSlowKillSlow = runProdCap({{FAST_X, 0}, {SLOW_X, 0}}, {0.0, KILL_INF_R});
                const MilliFunds pureSlowNoHq = [&]() {
                    ProductionModelInput inp;
                    inp.planWorkBudget = TEST_WORK;
                    inp.width = W; inp.height = H; inp.horizonTurns = PROD_H;
                    inp.currentFunds = FUNDS_R; inp.nextTurnIncome = INC_CITY; inp.computeOwnSiteSurpluses = false;
                    inp.grids.push_back(makeGrid(W, H, [](int, int) { return 1; }));
                    ProductionUnitTemplate tank;
                    tank.unitId = QStringLiteral("LIGHT_TANK"); tank.cost = COST_TANK; tank.movementPoints = MP_TANK;
                    tank.gridId = 0; tank.hasWeapons = true; tank.canMoveAndFire = true; tank.minRange = 1; tank.maxRange = 1;
                    tank.baseDamageVsEnemy = {KILL_INF_R}; tank.returnDamageFromEnemy = {0.0};
                    tank.enemyFirstStrikeVsMe = {0.0}; tank.counterDamageWhenStruck = {0.0};
                    inp.templates = {tank};
                    inp.sites.push_back({.tile = {1, 0}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"),
                                         .buildableTemplateIndices = {0}});
                    inp.enemies.push_back({.knowledgeUnitIndex = 11, .tile = {SLOW_X, 0}, .gridId = 0,
                                           .replacementCost = COST_INF, .hp = UNIFIED_PROD_FULL_HP,
                                           .movementPoints = MP_INF, .minRange = 1, .maxRange = 1,
                                           .canMoveAndFire = true, .canCapture = true, .captureRate = CAP_FULL});
                    const std::array<TilePoint, 1> openSites{TilePoint{1, 0}};
                    return UnifiedProductionModel(inp).planBuilds(openSites, FUNDS_R).todayUtility;
                }();
                const std::string lrMsg = "v5.15(Law R): earliest-tier cappers split single-HQ stake and strictly slower capper gets $0 [oneFast=" +
                    std::to_string(oneFast) + " twoTied=" + std::to_string(twoTiedKillOne) +
                    " slowBehindFast=" + std::to_string(fastPlusSlowKillSlow) + " pureSlow=" + std::to_string(pureSlowNoHq) + "]";
                expect(oneFast > pureSlowNoHq && twoTiedKillOne > pureSlowNoHq &&
                       twoTiedKillOne < oneFast && fastPlusSlowKillSlow == pureSlowNoHq, lrMsg.c_str());
            }
            // Law S (v5.15-prod-single-prop-capper-conserve): Indirect zone-denial skips covered threatening cappers and undefended-threatless own properties.
            {
                static constexpr int W = 6, H = 3, PROD_H = 6, EN_X = 3, FAC_Y = 2;
                static constexpr MilliFunds HQ_LOSS_S = 50'000'000, FUNDS_S = 7'000'000;
                static constexpr double ARTY_CHIP_S = 10.0, DEF_KILL_S = 110.0;
                auto runZoneDenial = [&](bool includeThreat, bool coverThreat, bool withLiveDefender) -> MilliFunds {
                    ProductionModelInput inp;
                    inp.planWorkBudget = TEST_WORK;
                    inp.width = W; inp.height = H; inp.horizonTurns = PROD_H;
                    inp.currentFunds = FUNDS_S; inp.nextTurnIncome = INC_CITY; inp.computeOwnSiteSurpluses = false;
                    inp.grids.push_back(makeGrid(W, H, [](int, int) { return 1; }));
                    ProductionUnitTemplate arty;
                    arty.unitId = QStringLiteral("ARTILLERY"); arty.cost = COST_ARTY; arty.movementPoints = MP_ARTY;
                    arty.gridId = 0; arty.hasWeapons = true; arty.canMoveAndFire = false;
                    arty.minRange = ARTY_MIN_R; arty.maxRange = ARTY_MAX_R;
                    ProductionUnitTemplate defTmpl;
                    defTmpl.unitId = QStringLiteral("LIGHT_TANK"); defTmpl.cost = COST_TANK; defTmpl.movementPoints = MP_TANK;
                    defTmpl.gridId = 0; defTmpl.hasWeapons = true; defTmpl.canMoveAndFire = true;
                    defTmpl.minRange = 1; defTmpl.maxRange = 1;
                    if (includeThreat)
                    {
                        arty.baseDamageVsEnemy = {ARTY_CHIP_S}; arty.returnDamageFromEnemy = {0.0};
                        arty.enemyFirstStrikeVsMe = {0.0}; arty.counterDamageWhenStruck = {0.0};
                        defTmpl.baseDamageVsEnemy = {DEF_KILL_S}; defTmpl.returnDamageFromEnemy = {0.0};
                        defTmpl.enemyFirstStrikeVsMe = {0.0}; defTmpl.counterDamageWhenStruck = {0.0};
                        inp.enemies.push_back({.knowledgeUnitIndex = 10, .tile = {EN_X, 0}, .gridId = 0,
                                               .replacementCost = COST_INF, .hp = UNIFIED_PROD_FULL_HP,
                                               .movementPoints = MP_INF, .minRange = 1, .maxRange = 1,
                                               .canMoveAndFire = true, .canCapture = true, .captureRate = CAP_FULL,
                                               .initialFriendlyCoverage = coverThreat ? 1.0 : 0.0});
                    }
                    inp.templates = {arty, defTmpl};
                    inp.sites.push_back({.tile = {0, FAC_Y}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"),
                                         .buildableTemplateIndices = {0}});
                    inp.ownProperties.push_back({.tile = {0, 0}, .captureLoss = HQ_LOSS_S, .isHq = true, .income = INC_CITY});
                    inp.ownStrategicLoss[{0, 0}] = HQ_LOSS_S;
                    if (withLiveDefender && includeThreat)
                    {
                        ProductionFriendlyCombatUnit def;
                        def.tile = {1, 0}; def.gridId = 0; def.movementPoints = MP_TANK;
                        def.minRange = 1; def.maxRange = 1; def.canMoveAndFire = true;
                        def.liveCapital = COST_TANK; def.replacementCost = COST_TANK; def.templateIndex = 1;
                        inp.friendlyCombatUnits.push_back(def);
                    }
                    const std::array<TilePoint, 1> openSites{TilePoint{0, FAC_Y}};
                    return UnifiedProductionModel(inp).planBuilds(openSites, FUNDS_S).todayUtility;
                };
                const MilliFunds uncovThreat = runZoneDenial(true, false, false);
                const MilliFunds covThreat = runZoneDenial(true, true, false);
                const MilliFunds noThreat = runZoneDenial(false, false, false);
                const MilliFunds liveDef = runZoneDenial(true, false, true);
                const std::string lsMsg = "v5.15(Law S): indirect zone denial fires only on active uncovered undefended own-prop threats [uncov=" +
                    std::to_string(uncovThreat) + " cov=" + std::to_string(covThreat) +
                    " none=" + std::to_string(noThreat) + " liveDef=" + std::to_string(liveDef) + "]";
                expect(uncovThreat > COST_INF && covThreat == 0 && noThreat == 0 && liveDef <= COST_INF, lsMsg.c_str());
            }
        }

        MilliFunds evalLawTPass2Reopt(std::uint64_t sess, int megaX)
        {
            static constexpr int W_T = 10, H_T = 3, INF_X_T = 2, MECH_X_T = 6, ARTY_X_T = 8;
            static constexpr qint32 ID_INF_T = 7911, ID_MEGA_T = 7912, ID_EMECH_T = 7913, ID_EARTY_T = 7914;
            static constexpr MilliFunds COST_MECH_T = 3'000'000;
            static constexpr double DMG_INF_T = 100.0, DMG_MEGA_T = 110.0, DMG_COVER_T = 100.0;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_T; loc->height = H_T;
            loc->grids = {makeGrid(W_T, H_T, [](int, int) { return 1; })};
            auto pInf = makePawn(ID_INF_T, {INF_X_T, 1}, MP_INF, COST_INF, false, false, 0, 0);
            auto pMega = makePawn(ID_MEGA_T, {megaX, 2}, MP_INF, COST_BSHIP, false, false, 0, 0);
            auto pMech = makePawn(ID_EMECH_T, {MECH_X_T, 1}, 0, COST_MECH_T, true, false, 0, 0);
            pMech.hasNativeWeapon = false;
            auto pArty = makePawn(ID_EARTY_T, {ARTY_X_T, 1}, 0, COST_ARTY, true, false, 0, 0);
            loc->units = {pInf, pMega, pMech, pArty};
            loc->weapon = [](int a, int d, int dist) {
                if (a == 0 && d == 2 && dist == 1)
                    return DMG_INF_T;
                if (a == 1 && d == 2 && dist == 1)
                    return DMG_MEGA_T;
                if (a == IDX_3 && (d == 0 || d == 1) && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R)
                    return DMG_COVER_T;
                return 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W_T, H_T, {
                makeKnown({INF_X_T, 1}, 0, MP_INF, 1, 1, true, true, false),
                makeKnown({megaX, 2}, 0, MP_INF, 1, 1, true, true, false),
                makeKnown({MECH_X_T, 1}, 1, 0, 0, 0, false, false, false),
                makeKnown({ARTY_X_T, 1}, 1, 0, ARTY_MIN_R, ARTY_MAX_R, true, false, false)});
            const auto built = buildProb(
                sess,
                {{ID_INF_T, {INF_X_T, 1}}, {ID_MEGA_T, {megaX, 2}}, {ID_EMECH_T, {MECH_X_T, 1}}, {ID_EARTY_T, {ARTY_X_T, 1}}},
                {{0, ID_INF_T, {makePosCand(0, {INF_X_T, 1}, {INF_X_T, 1}, COST_INF)}},
                 {1, ID_MEGA_T, {makePosCand(1, {megaX, 2}, {megaX, 2}, COST_BSHIP)}}},
                {NO_STOCK_ROW, NO_STOCK_ROW});
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_T, H_T, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W_T), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            const UnifiedTeamScore sc = ev.evaluate(std::array<int, 2>{0, 0});
            return sc.valid ? sc.forwardCoverage : -1;
        }

        MilliFunds evalLawUSameLandmassEvac(std::uint64_t sess, int enemyX)
        {
            static constexpr int W_U = 18, H_U = 1, MECH_X_U = 9, APC_X_U = 10, MP_MECH_U = 2, MP_EN_U = 3;
            static constexpr qint32 ID_MECH_U = 7921, ID_APC_U = 7922, ID_ETANK_U = 7923;
            static constexpr MilliFunds COST_MECH_U = 3'000'000, COST_APC_U = 5'000'000;
            static constexpr double KILL_DMG_U = 120.0;
            const bool withThreat = enemyX >= 0;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_U; loc->height = H_U;
            loc->grids = {makeGrid(W_U, H_U, [](int, int) { return 1; })};
            auto pM = makePawn(ID_MECH_U, {MECH_X_U, 0}, MP_MECH_U, COST_MECH_U, false, false, 0, 0);
            pM.capper = true; pM.hasNativeWeapon = false;
            auto pA = makePawn(ID_APC_U, {APC_X_U, 0}, MP_TANK, COST_APC_U, false, false, 0, 0);
            pA.hasNativeWeapon = false; pA.transportCapacity = true; pA.loadingPlace = 1;
            pA.compatiblePassengerKis = {0};
            loc->units = {pM, pA};
            if (withThreat)
                loc->units.push_back(makePawn(ID_ETANK_U, {enemyX, 0}, MP_EN_U, COST_TANK, true, false, 0, 0));
            loc->transportUnloadTerrainMask[1] = std::vector<std::uint8_t>(static_cast<std::size_t>(W_U * H_U), 1);
            loc->weapon = [withThreat](int a, int d, int dist) {
                return (withThreat && a == 2 && d == 0 && dist == 1) ? KILL_DMG_U : 0.0;
            };
            KnownUnit kM = makeKnown({MECH_X_U, 0}, 0, MP_MECH_U, 0, 0, false, false, false);
            kM.canCapture = true; kM.captureRate = CAP_FULL;
            KnownUnit kA = makeKnown({APC_X_U, 0}, 0, MP_TANK, 0, 0, false, false, false);
            std::vector<KnownUnit> knowns{kM, kA};
            std::vector<KnownUnitLink> links{{ID_MECH_U, {MECH_X_U, 0}}, {ID_APC_U, {APC_X_U, 0}}};
            if (withThreat)
            {
                knowns.push_back(makeKnown({enemyX, 0}, 1, MP_EN_U, 1, 1, true, true, false));
                links.push_back({ID_ETANK_U, {enemyX, 0}});
            }
            const auto k = BattlefieldKnowledge::forTest(W_U, H_U, knowns);
            const auto built = buildProb(
                sess, links,
                {{0, ID_MECH_U, {makePosCand(0, {MECH_X_U, 0}, {MECH_X_U, 0}, COST_MECH_U)}},
                 {1, ID_APC_U, {makePosCand(1, {APC_X_U, 0}, {APC_X_U, 0}, COST_APC_U)}}},
                {NO_STOCK_ROW, NO_STOCK_ROW});
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_U, H_U, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W_U), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            const UnifiedTeamScore sc = ev.evaluate(std::array<int, 2>{0, 0});
            return sc.valid ? sc.transportValue : -1;
        }

        F1RetaliationResult evalLawV1AF1Vacate(std::uint64_t sess, int blockerMp)
        {
            static constexpr int W_VA = 6, H_VA = 2, BAIT_X_VA = 3, BLK_X_VA = 4, RET_X_VA = 2, EN_X_VA = 5, HALF_STEPS_VA = 5;
            static constexpr qint32 ID_BAIT_VA = 7931, ID_BLK_VA = 7932, ID_RET_VA = 7933, ID_EN_VA = 7934;
            static constexpr MilliFunds HIT_STAKE_VA = 500'000;
            static constexpr double KILL_DMG_VA = 120.0;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_VA; loc->height = H_VA;
            loc->grids = {makeGrid(W_VA, H_VA, [](int, int) { return 1; })};
            auto pBait = makePawn(ID_BAIT_VA, {BAIT_X_VA, 0}, 0, COST_INF, false, false, 0, 0);
            pBait.hasNativeWeapon = false;
            auto pBlk = makePawn(ID_BLK_VA, {BLK_X_VA, 1}, blockerMp, COST_INF, false, false, 0, 0);
            pBlk.hasNativeWeapon = false;
            auto pRet = makePawn(ID_RET_VA, {RET_X_VA, 1}, 2, COST_HTANK, false, false, 0, 0);
            auto pEn = makePawn(ID_EN_VA, {EN_X_VA, 0}, 1, COST_HTANK, true, false, 0, 0);
            loc->units = {pBait, pBlk, pRet, pEn};
            loc->weapon = [](int a, int d, int dist) {
                if (a == 2 && d == IDX_3 && dist == 1)
                    return KILL_DMG_VA;
                return 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W_VA, H_VA, {
                makeKnown({BAIT_X_VA, 0}, 0, 0, 0, 0, false, false, false),
                makeKnown({BLK_X_VA, 1}, 0, blockerMp, 0, 0, false, false, false),
                makeKnown({RET_X_VA, 1}, 0, 2, 1, 1, true, true, false),
                makeKnown({EN_X_VA, 0}, 1, 1, 1, 1, true, true, false)});
            const auto built = buildProb(
                sess,
                {{ID_BAIT_VA, {BAIT_X_VA, 0}}, {ID_BLK_VA, {BLK_X_VA, 1}}, {ID_RET_VA, {RET_X_VA, 1}}, {ID_EN_VA, {EN_X_VA, 0}}},
                {{0, ID_BAIT_VA, {makePosCand(0, {BAIT_X_VA, 0}, {BAIT_X_VA, 0}, COST_INF)}},
                 {1, ID_BLK_VA, {makePosCand(1, {BLK_X_VA, 1}, {BLK_X_VA, 1}, COST_INF)}},
                 {2, ID_RET_VA, {makePosCand(2, {RET_X_VA, 1}, {RET_X_VA, 1}, COST_HTANK)}}},
                {NO_STOCK_ROW, NO_STOCK_ROW, NO_STOCK_ROW});
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_VA, H_VA, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W_VA), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            ReplyPassEvaluation eval;
            eval.actors = {
                {.actorSlot = 0, .engineUnitId = ID_BAIT_VA, .candidateIndex = 0, .dayStartSteps = UNIT_HP_STEPS,
                 .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = HALF_STEPS_VA},
                {.actorSlot = 1, .engineUnitId = ID_BLK_VA, .candidateIndex = 0, .dayStartSteps = UNIT_HP_STEPS,
                 .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = UNIT_HP_STEPS},
                {.actorSlot = 2, .engineUnitId = ID_RET_VA, .candidateIndex = 0, .dayStartSteps = UNIT_HP_STEPS,
                 .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = UNIT_HP_STEPS}};
            eval.shots = {ReplyPassShot{
                .shooterIndex = IDX_3, .target = 0, .hpStepsBefore = UNIT_HP_STEPS, .hpStepsAfter = HALF_STEPS_VA,
                .counterCapital = 0, .firingTile = {EN_X_VA - 1, 0}, .realBefore = static_cast<double>(UNIT_HP_STEPS),
                .realAfter = static_cast<double>(HALF_STEPS_VA), .targetCapital = HIT_STAKE_VA, .targetKnowledge = 0}};
            return ev.testF1RetaliationResult(eval);
        }

        F1RetaliationResult evalLawV1AChainVacate(std::uint64_t sess, int blk1Mp, int blk2Mp, int blk3Mp)
        {
            static constexpr int W_VC = 7, H_VC = 2, BAIT_X = 5, EN_X = 6, RET_X = 1, MP_RET = 5, HALF_STEPS_VC = 5;
            static constexpr int BLK1_X = 6, BLK2_X = 5, BLK3_X = 4, IDX_BLK3 = 3, IDX_RET = 4, IDX_EN = 5;
            static constexpr qint32 ID_BAIT = 7935, ID_B1 = 7936, ID_B2 = 7937, ID_B3 = 7938, ID_RET = 7939, ID_EN = 7940;
            static constexpr MilliFunds HIT_STAKE_VC = 500'000;
            static constexpr double KILL_DMG_VC = 120.0;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_VC; loc->height = H_VC;
            // Only (5,0) and (6,0) on top row are enterable so bottom row is a strict 1D vacate corridor.
            loc->grids = {makeGrid(W_VC, H_VC, [](int x, int y) { return (y == 1 || x >= BAIT_X) ? 1 : -1; })};
            auto pBait = makePawn(ID_BAIT, {BAIT_X, 0}, 0, COST_INF, false, false, 0, 0);
            pBait.hasNativeWeapon = false;
            auto pB1 = makePawn(ID_B1, {BLK1_X, 1}, blk1Mp, COST_INF, false, false, 0, 0);
            pB1.hasNativeWeapon = false;
            auto pB2 = makePawn(ID_B2, {BLK2_X, 1}, blk2Mp, COST_INF, false, false, 0, 0);
            pB2.hasNativeWeapon = false;
            auto pB3 = makePawn(ID_B3, {BLK3_X, 1}, blk3Mp, COST_INF, false, false, 0, 0);
            pB3.hasNativeWeapon = false;
            auto pRet = makePawn(ID_RET, {RET_X, 1}, MP_RET, COST_HTANK, false, false, 0, 0);
            auto pEn = makePawn(ID_EN, {EN_X, 0}, 1, COST_HTANK, true, false, 0, 0);
            loc->units = {pBait, pB1, pB2, pB3, pRet, pEn};
            loc->weapon = [](int a, int d, int dist) {
                return (a == IDX_RET && d == IDX_EN && dist == 1) ? KILL_DMG_VC : 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W_VC, H_VC, {
                makeKnown({BAIT_X, 0}, 0, 0, 0, 0, false, false, false),
                makeKnown({BLK1_X, 1}, 0, blk1Mp, 0, 0, false, false, false),
                makeKnown({BLK2_X, 1}, 0, blk2Mp, 0, 0, false, false, false),
                makeKnown({BLK3_X, 1}, 0, blk3Mp, 0, 0, false, false, false),
                makeKnown({RET_X, 1}, 0, MP_RET, 1, 1, true, true, false),
                makeKnown({EN_X, 0}, 1, 1, 1, 1, true, true, false)});
            const auto built = buildProb(
                sess,
                {{ID_BAIT, {BAIT_X, 0}}, {ID_B1, {BLK1_X, 1}}, {ID_B2, {BLK2_X, 1}},
                 {ID_B3, {BLK3_X, 1}}, {ID_RET, {RET_X, 1}}, {ID_EN, {EN_X, 0}}},
                {{0, ID_BAIT, {makePosCand(0, {BAIT_X, 0}, {BAIT_X, 0}, COST_INF)}},
                 {1, ID_B1, {makePosCand(1, {BLK1_X, 1}, {BLK1_X, 1}, COST_INF)}},
                 {2, ID_B2, {makePosCand(2, {BLK2_X, 1}, {BLK2_X, 1}, COST_INF)}},
                 {IDX_BLK3, ID_B3, {makePosCand(IDX_BLK3, {BLK3_X, 1}, {BLK3_X, 1}, COST_INF)}},
                 {IDX_RET, ID_RET, {makePosCand(IDX_RET, {RET_X, 1}, {RET_X, 1}, COST_HTANK)}}},
                {NO_STOCK_ROW, NO_STOCK_ROW, NO_STOCK_ROW, NO_STOCK_ROW, NO_STOCK_ROW});
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_VC, H_VC, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W_VC), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            ReplyPassEvaluation eval;
            eval.actors = {
                {.actorSlot = 0, .engineUnitId = ID_BAIT, .candidateIndex = 0, .dayStartSteps = UNIT_HP_STEPS,
                 .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = HALF_STEPS_VC},
                {.actorSlot = 1, .engineUnitId = ID_B1, .candidateIndex = 0, .dayStartSteps = UNIT_HP_STEPS,
                 .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = UNIT_HP_STEPS},
                {.actorSlot = 2, .engineUnitId = ID_B2, .candidateIndex = 0, .dayStartSteps = UNIT_HP_STEPS,
                 .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = UNIT_HP_STEPS},
                {.actorSlot = IDX_BLK3, .engineUnitId = ID_B3, .candidateIndex = 0, .dayStartSteps = UNIT_HP_STEPS,
                 .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = UNIT_HP_STEPS},
                {.actorSlot = IDX_RET, .engineUnitId = ID_RET, .candidateIndex = 0, .dayStartSteps = UNIT_HP_STEPS,
                 .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = UNIT_HP_STEPS}};
            eval.shots = {ReplyPassShot{
                .shooterIndex = IDX_EN, .target = 0, .hpStepsBefore = UNIT_HP_STEPS, .hpStepsAfter = HALF_STEPS_VC,
                .counterCapital = 0, .firingTile = {EN_X, 0}, .realBefore = static_cast<double>(UNIT_HP_STEPS),
                .realAfter = static_cast<double>(HALF_STEPS_VC), .targetCapital = HIT_STAKE_VC, .targetKnowledge = 0}};
            return ev.testF1RetaliationResult(eval);
        }

        MilliFunds evalLawV1BDeterrenceClosure(std::uint64_t sess, int retX)
        {
            static constexpr int W_VB = 12, H_VB = 3, BAIT_X_VB = 5, ARTY_X_VB = 3, FIN_X_VB = 2, EN_X_VB = 11, MP_EN_VB = 5;
            static constexpr qint32 ID_BAIT_VB = 7941, ID_ARTY_VB = 7942, ID_FIN_VB = 7943, ID_RET_VB = 7944, ID_EN_VB = 7945;
            static constexpr double EN_CHIP_VB = 60.0, ARTY_CHIP_VB = 2.0, RET_DMG_VB = 5.0, FIN_KILL_VB = 100.0;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_VB; loc->height = H_VB;
            loc->grids = {makeGrid(W_VB, H_VB, [](int, int) { return 1; })};
            auto pBait = makePawn(ID_BAIT_VB, {BAIT_X_VB, 1}, 0, COST_INF, false, false, 0, 0);
            pBait.hasNativeWeapon = false;
            auto pArty = makePawn(ID_ARTY_VB, {ARTY_X_VB, 1}, 0, COST_ARTY, false, false, 0, 0);
            auto pFin = makePawn(ID_FIN_VB, {FIN_X_VB, 2}, 2, COST_ARTY, false, false, 0, 0);
            auto pRet = makePawn(ID_RET_VB, {retX, 0}, MP_INF, COST_TANK, false, false, 0, 0);
            auto pEn = makePawn(ID_EN_VB, {EN_X_VB, 1}, MP_EN_VB, COST_BSHIP, true, false, 0, 0);
            loc->units = {pBait, pArty, pFin, pRet, pEn};
            loc->weapon = [](int a, int d, int dist) {
                if (a == 1 && d == IDX_4 && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R)
                    return ARTY_CHIP_VB;
                if (a == 2 && d == IDX_4 && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R)
                    return FIN_KILL_VB;
                if (a == IDX_3 && d == IDX_4 && dist == 1)
                    return RET_DMG_VB;
                return 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W_VB, H_VB, {
                makeKnown({BAIT_X_VB, 1}, 0, 0, 0, 0, false, false, false),
                makeKnown({ARTY_X_VB, 1}, 0, 0, ARTY_MIN_R, ARTY_MAX_R, true, false, false),
                makeKnown({FIN_X_VB, 2}, 0, 2, ARTY_MIN_R, ARTY_MAX_R, true, false, false),
                makeKnown({retX, 0}, 0, MP_INF, 1, 1, true, true, false),
                makeKnown({EN_X_VB, 1}, 1, MP_EN_VB, 1, 1, true, true, false)});
            CandidateBundle cBait = makePosCand(0, {BAIT_X_VB, 1}, {BAIT_X_VB, 1}, COST_INF);
            auto tfBait = std::make_shared<ReplyTileFacts>();
            tfBait->target = {BAIT_X_VB, 1};
            tfBait->shooters.push_back(ReplyShooterFacts{
                .slot = 0, .shooterIndex = IDX_4, .tile = {EN_X_VB, 1}, .dayStartHpSteps = UNIT_HP_STEPS,
                .distance = 1, .live = true, .direct = true, .firingTiles = {{BAIT_X_VB + 1, 1}}, .cost = COST_BSHIP});
            auto rfBait = std::make_shared<ReplyFacts>(*cBait.replyFacts);
            rfBait->tile = tfBait;
            rfBait->shots.assign(1, ReplyShotBase{EN_CHIP_VB, EN_CHIP_VB, 0.0});
            cBait.replyFacts = std::move(rfBait);
            const auto built = buildProb(
                sess,
                {{ID_BAIT_VB, {BAIT_X_VB, 1}}, {ID_ARTY_VB, {ARTY_X_VB, 1}}, {ID_FIN_VB, {FIN_X_VB, 2}},
                 {ID_RET_VB, {retX, 0}}, {ID_EN_VB, {EN_X_VB, 1}}},
                {{0, ID_BAIT_VB, {cBait}},
                 {1, ID_ARTY_VB, {makePosCand(1, {ARTY_X_VB, 1}, {ARTY_X_VB, 1}, COST_ARTY)}},
                 {2, ID_FIN_VB, {makePosCand(2, {FIN_X_VB, 2}, {FIN_X_VB, 2}, COST_ARTY)}},
                 {IDX_3, ID_RET_VB, {makePosCand(IDX_3, {retX, 0}, {retX, 0}, COST_TANK)}}},
                {NO_STOCK_ROW, NO_STOCK_ROW, NO_STOCK_ROW, NO_STOCK_ROW});
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_VB, H_VB, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W_VB), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            const UnifiedTeamScore sc = ev.evaluate(std::array<int, IDX_4>{0, 0, 0, 0});
            return sc.valid ? sc.worstEconomicValue : std::numeric_limits<MilliFunds>::min();
        }

        MilliFunds evalLawWCausalOurF1ToOppF1(std::uint64_t sess, double killerDmg, double enemyDmg)
        {
            static constexpr int W_W = 6, H_W = 2, EN_X_W = 4;
            static constexpr qint32 ID_KILL_W = 7951, ID_TGT_W = 7952, ID_EN_W = 7953;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_W; loc->height = H_W;
            loc->grids = {makeGrid(W_W, H_W, [](int, int) { return 1; })};
            auto pKil = makePawn(ID_KILL_W, {0, 0}, MP_INF, COST_HTANK, false, false, 0, 0);
            auto pTgt = makePawn(ID_TGT_W, {1, 0}, 0, COST_HTANK, false, false, 0, 0);
            pTgt.hasNativeWeapon = false;
            auto pEn = makePawn(ID_EN_W, {EN_X_W, 0}, 2, COST_BSHIP, true, false, 0, 0);
            loc->units = {pKil, pTgt, pEn};
            loc->weapon = [killerDmg, enemyDmg](int a, int d, int dist) {
                if (a == 0 && d == 2 && dist == 1)
                    return killerDmg;
                if (a == 2 && d == 1 && dist == 1)
                    return enemyDmg;
                return 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W_W, H_W, {
                makeKnown({0, 0}, 0, MP_INF, 1, 1, true, true, false),
                makeKnown({1, 0}, 0, 0, 0, 0, false, false, false),
                makeKnown({EN_X_W, 0}, 1, 2, 1, 1, true, true, false)});
            const auto built = buildProb(
                sess,
                {{ID_KILL_W, {0, 0}}, {ID_TGT_W, {1, 0}}, {ID_EN_W, {EN_X_W, 0}}},
                {{0, ID_KILL_W, {makePosCand(0, {0, 0}, {0, 0}, COST_HTANK)}},
                 {1, ID_TGT_W, {makePosCand(1, {1, 0}, {1, 0}, COST_HTANK)}}},
                {NO_STOCK_ROW, NO_STOCK_ROW});
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_W, H_W, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W_W), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            const UnifiedTeamScore sc = ev.evaluate(std::array<int, 2>{0, 0});
            return sc.valid ? sc.forwardCoverage : std::numeric_limits<MilliFunds>::min();
        }

        std::pair<UnifiedTeamScore, UnifiedTeamScore> evalLawXEnemyHqConservation(
            std::uint64_t sess, bool withLiveCascade)
        {
            static constexpr int W_X = 14, H_X = 2, INF_X = 9, INF_FWD_X = 11, APC_X = 8, APC_BACK_X = 6;
            static constexpr int HQ_X = 13, GUARD_X = 11, FT1_X = 8, FT2_X = 9, MP_GUARD_X = 2;
            static constexpr qint32 ID_INF_X = 7961, ID_APC_X = 7962, ID_FT1_X = 7963, ID_FT2_X = 7964;
            static constexpr qint32 ID_EG_X = 7965, ID_EFAR_X = 7966;
            static constexpr MilliFunds COST_APC_X = 5'000'000;
            static constexpr double KILL_DMG_X = 120.0;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_X; loc->height = H_X;
            loc->grids = {makeGrid(W_X, H_X, [](int, int) { return 1; })};
            auto pInf = makePawn(ID_INF_X, {INF_X, 0}, MP_INF, COST_INF, false, false, 0, 0);
            pInf.capper = true; pInf.hasNativeWeapon = false;
            auto pApc = makePawn(ID_APC_X, {APC_X, 0}, MP_TANK, COST_APC_X, false, false, 0, 0);
            pApc.hasNativeWeapon = false; pApc.transportCapacity = true; pApc.loadingPlace = 1;
            pApc.compatiblePassengerKis = {0};
            auto pFt1 = makePawn(ID_FT1_X, {FT1_X, 1}, MP_TANK, COST_HTANK, false, false, 0, 0);
            auto pFt2 = makePawn(ID_FT2_X, {FT2_X, 1}, MP_TANK, COST_HTANK, false, false, 0, 0);
            auto pGuard = makePawn(ID_EG_X, {GUARD_X, 1}, MP_GUARD_X, COST_TANK, true, false, 0, 0);
            loc->units = {pInf, pApc, pFt1, pFt2, pGuard};
            if (withLiveCascade)
            {
                auto pFar = makePawn(ID_EFAR_X, {HQ_X, 1}, 0, COST_BSHIP, true, false, 0, 0);
                pFar.hasNativeWeapon = false;
                loc->units.push_back(pFar);
            }
            loc->transportUnloadTerrainMask[1] = std::vector<std::uint8_t>(static_cast<std::size_t>(W_X * H_X), 1);
            loc->weapon = [](int a, int d, int dist) {
                if (dist != 1)
                    return 0.0;
                if ((a == 2 || a == IDX_3) && d == IDX_4)
                    return KILL_DMG_X;
                if (a == IDX_4 && d == 0)
                    return KILL_DMG_X;
                return 0.0;
            };
            KnownUnit kInf = makeKnown({INF_X, 0}, 0, MP_INF, 0, 0, false, false, false);
            kInf.canCapture = true; kInf.captureRate = CAP_FULL;
            std::vector<KnownUnit> knowns{
                kInf,
                makeKnown({APC_X, 0}, 0, MP_TANK, 0, 0, false, false, false),
                makeKnown({FT1_X, 1}, 0, MP_TANK, 1, 1, true, true, false),
                makeKnown({FT2_X, 1}, 0, MP_TANK, 1, 1, true, true, false),
                makeKnown({GUARD_X, 1}, 1, MP_GUARD_X, 1, 1, true, true, false)};
            std::vector<KnownUnitLink> links{
                {ID_INF_X, {INF_X, 0}}, {ID_APC_X, {APC_X, 0}}, {ID_FT1_X, {FT1_X, 1}},
                {ID_FT2_X, {FT2_X, 1}}, {ID_EG_X, {GUARD_X, 1}}};
            if (withLiveCascade)
            {
                knowns.push_back(makeKnown({HQ_X, 1}, 1, 0, 0, 0, false, false, false));
                links.push_back({ID_EFAR_X, {HQ_X, 1}});
            }
            const auto k = BattlefieldKnowledge::forTest(W_X, H_X, knowns);
            PropertyFacts hq = makeProp(HQ_X, 0, 1, false, ObjectiveKind::Headquarters);
            hq.baseIncome = 0; hq.incomePerTurn = 0; hq.rawIncomePerTurn = 0;
            const std::vector<PropertyFacts> props{hq};
            ProductionModelInput prodInp;
            prodInp.width = W_X; prodInp.height = H_X; prodInp.horizonTurns = HORIZON_STD;
            prodInp.planWorkBudget = TEST_WORK;
            prodInp.grids = {makeGrid(W_X, H_X, [](int, int) { return 1; })};
            prodInp.properties.push_back({.tile = {HQ_X, 0}, .income = 0, .owner = OwnerSign::Enemy,
                                          .hqEliminationValue = COST_BSHIP});
            const UnifiedProductionModel prodMdl(prodInp);
            CandidateBundle cInfFwd = makePosCand(0, {INF_X, 0}, {INF_FWD_X, 0}, COST_INF);
            CandidateBundle cInfLoad = makePosCand(0, {INF_X, 0}, {APC_X, 0}, COST_INF);
            ServiceFacts loadSf;
            loadSf.serviceKind = ServiceActionKind::Load;
            loadSf.partnerUnitId = 1;
            loadSf.partnerKnowledgeIndex = 1;
            loadSf.transportSlotsAvailable = 1;
            cInfLoad.bundle.components.push_back(serviceComponent(loadSf));
            CandidateBundle cApcWait = makePosCand(1, {APC_X, 0}, {APC_X, 0}, COST_APC_X);
            CandidateBundle cApcBack = makePosCand(1, {APC_X, 0}, {APC_BACK_X, 0}, COST_APC_X);
            const auto field = PropertyStockDiagnosticFixture::line({
                .width = W_X, .horizon = HORIZON_STD, .points = CAP_POINTS, .rate = CAP_FULL,
                .movementPoints = MP_INF, .rowX = INF_X, .carried = 0,
                .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                .columns = {{.x = HQ_X, .income = 0, .owner = OwnerSign::Enemy}}});
            const auto built = buildProb(
                sess, links,
                {{0, ID_INF_X, {cInfFwd, cInfLoad}},
                 {1, ID_APC_X, {cApcWait, cApcBack}},
                 {2, ID_FT1_X, {makePosCand(2, {FT1_X, 1}, {FT1_X, 1}, COST_HTANK)}},
                 {IDX_3, ID_FT2_X, {makePosCand(IDX_3, {FT2_X, 1}, {FT2_X, 1}, COST_HTANK)}}},
                {0, NO_STOCK_ROW, NO_STOCK_ROW, NO_STOCK_ROW});
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_X, H_X, loc);
            UnifiedTeamEvaluator ev(
                *built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn(), &prodMdl);
            const UnifiedTeamScore walkSc = ev.evaluate(std::array<int, IDX_4>{0, 0, 0, 0});
            const UnifiedTeamScore loadSc = ev.evaluate(std::array<int, IDX_4>{1, 1, 0, 0});
            return {walkSc, loadSc};
        }

        std::pair<UnifiedTeamScore, UnifiedTeamScore> evalLawXNeutralCityConservation(std::uint64_t sess)
        {
            static constexpr int W_X2 = 12, H_X2 = 2, INF_X2 = 7, INF_FWD_X2 = 9, APC_X2 = 6, APC_BACK_X2 = 4;
            static constexpr int CITY_X2 = 10, GUARD_X2 = 9, FT1_X2 = 6, FT2_X2 = 7, MP_GUARD_X2 = 2;
            static constexpr qint32 ID_INF_X2 = 7971, ID_APC_X2 = 7972, ID_FT1_X2 = 7973, ID_FT2_X2 = 7974, ID_EG_X2 = 7975;
            static constexpr MilliFunds COST_APC_X2 = 5'000'000;
            static constexpr double KILL_DMG_X2 = 120.0;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_X2; loc->height = H_X2;
            loc->grids = {makeGrid(W_X2, H_X2, [](int, int) { return 1; })};
            auto pInf = makePawn(ID_INF_X2, {INF_X2, 0}, MP_INF, COST_INF, false, false, 0, 0);
            pInf.capper = true; pInf.hasNativeWeapon = false;
            auto pApc = makePawn(ID_APC_X2, {APC_X2, 0}, MP_TANK, COST_APC_X2, false, false, 0, 0);
            pApc.hasNativeWeapon = false; pApc.transportCapacity = true; pApc.loadingPlace = 1;
            pApc.compatiblePassengerKis = {0};
            auto pFt1 = makePawn(ID_FT1_X2, {FT1_X2, 1}, MP_TANK, COST_HTANK, false, false, 0, 0);
            auto pFt2 = makePawn(ID_FT2_X2, {FT2_X2, 1}, MP_TANK, COST_HTANK, false, false, 0, 0);
            auto pGuard = makePawn(ID_EG_X2, {GUARD_X2, 1}, MP_GUARD_X2, COST_TANK, true, false, 0, 0);
            loc->units = {pInf, pApc, pFt1, pFt2, pGuard};
            loc->transportUnloadTerrainMask[1] = std::vector<std::uint8_t>(static_cast<std::size_t>(W_X2 * H_X2), 1);
            loc->weapon = [](int a, int d, int dist) {
                if (dist != 1)
                    return 0.0;
                if ((a == 2 || a == IDX_3) && d == IDX_4)
                    return KILL_DMG_X2;
                if (a == IDX_4 && d == 0)
                    return KILL_DMG_X2;
                return 0.0;
            };
            KnownUnit kInf = makeKnown({INF_X2, 0}, 0, MP_INF, 0, 0, false, false, false);
            kInf.canCapture = true; kInf.captureRate = CAP_FULL;
            const auto k = BattlefieldKnowledge::forTest(W_X2, H_X2, {
                kInf,
                makeKnown({APC_X2, 0}, 0, MP_TANK, 0, 0, false, false, false),
                makeKnown({FT1_X2, 1}, 0, MP_TANK, 1, 1, true, true, false),
                makeKnown({FT2_X2, 1}, 0, MP_TANK, 1, 1, true, true, false),
                makeKnown({GUARD_X2, 1}, 1, MP_GUARD_X2, 1, 1, true, true, false)});
            const std::vector<PropertyFacts> props{makeProp(CITY_X2, 0, NO_OWNER)};
            CandidateBundle cInfFwd = makePosCand(0, {INF_X2, 0}, {INF_FWD_X2, 0}, COST_INF);
            CandidateBundle cInfLoad = makePosCand(0, {INF_X2, 0}, {APC_X2, 0}, COST_INF);
            ServiceFacts loadSf;
            loadSf.serviceKind = ServiceActionKind::Load;
            loadSf.partnerUnitId = 1;
            loadSf.partnerKnowledgeIndex = 1;
            loadSf.transportSlotsAvailable = 1;
            cInfLoad.bundle.components.push_back(serviceComponent(loadSf));
            CandidateBundle cApcWait = makePosCand(1, {APC_X2, 0}, {APC_X2, 0}, COST_APC_X2);
            CandidateBundle cApcBack = makePosCand(1, {APC_X2, 0}, {APC_BACK_X2, 0}, COST_APC_X2);
            const auto field = PropertyStockDiagnosticFixture::line({
                .width = W_X2, .horizon = HORIZON_STD, .points = CAP_POINTS, .rate = CAP_FULL,
                .movementPoints = MP_INF, .rowX = INF_X2, .carried = 0,
                .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                .columns = {{.x = CITY_X2, .income = INC_CITY, .owner = OwnerSign::Neutral}}});
            const auto built = buildProb(
                sess,
                {{ID_INF_X2, {INF_X2, 0}}, {ID_APC_X2, {APC_X2, 0}}, {ID_FT1_X2, {FT1_X2, 1}},
                 {ID_FT2_X2, {FT2_X2, 1}}, {ID_EG_X2, {GUARD_X2, 1}}},
                {{0, ID_INF_X2, {cInfFwd, cInfLoad}},
                 {1, ID_APC_X2, {cApcWait, cApcBack}},
                 {2, ID_FT1_X2, {makePosCand(2, {FT1_X2, 1}, {FT1_X2, 1}, COST_HTANK)}},
                 {IDX_3, ID_FT2_X2, {makePosCand(IDX_3, {FT2_X2, 1}, {FT2_X2, 1}, COST_HTANK)}}},
                {0, NO_STOCK_ROW, NO_STOCK_ROW, NO_STOCK_ROW});
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_X2, H_X2, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            const UnifiedTeamScore walkSc = ev.evaluate(std::array<int, IDX_4>{0, 0, 0, 0});
            const UnifiedTeamScore loadSc = ev.evaluate(std::array<int, IDX_4>{1, 1, 0, 0});
            return {walkSc, loadSc};
        }

        std::pair<UnifiedTeamScore, UnifiedTeamScore> evalLawZZeroProdEnemyHqParity(std::uint64_t sess)
        {
            static constexpr int W_Z = 14, H_Z = 2, INF_Z = 7, APC_Z = 8, HQ_Z = 13;
            static constexpr qint32 ID_INF_Z = 7981, ID_APC_Z = 7982, ID_EFAR_Z = 7983;
            static constexpr MilliFunds COST_APC_Z = 5'000'000;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_Z; loc->height = H_Z;
            loc->transporterRefresh = false;
            loc->grids = {makeGrid(W_Z, H_Z, [](int, int) { return 1; })};
            auto pInf = makePawn(ID_INF_Z, {INF_Z, 0}, MP_INF, COST_INF, false, false, 0, 0);
            pInf.capper = true; pInf.hasNativeWeapon = false;
            auto pApc = makePawn(ID_APC_Z, {APC_Z, 0}, MP_TANK, COST_APC_Z, false, false, 0, 0);
            pApc.hasNativeWeapon = false; pApc.transportCapacity = true; pApc.loadingPlace = 1;
            pApc.compatiblePassengerKis = {0};
            auto pFar = makePawn(ID_EFAR_Z, {HQ_Z, 1}, 0, COST_BSHIP, true, false, 0, 0);
            pFar.hasNativeWeapon = false;
            loc->units = {pInf, pApc, pFar};
            loc->transportUnloadTerrainMask[1] = std::vector<std::uint8_t>(static_cast<std::size_t>(W_Z * H_Z), 1);
            KnownUnit kInf = makeKnown({INF_Z, 0}, 0, MP_INF, 0, 0, false, false, false);
            kInf.canCapture = true; kInf.captureRate = CAP_FULL;
            const auto k = BattlefieldKnowledge::forTest(W_Z, H_Z, {
                kInf,
                makeKnown({APC_Z, 0}, 0, MP_TANK, 0, 0, false, false, false),
                makeKnown({HQ_Z, 1}, 1, 0, 0, 0, false, false, false)});
            PropertyFacts hq = makeProp(HQ_Z, 0, 1, false, ObjectiveKind::Headquarters);
            hq.baseIncome = 0; hq.incomePerTurn = 0; hq.rawIncomePerTurn = RAW_INC;
            const std::vector<PropertyFacts> props{hq};
            CandidateBundle cInfWait = makePosCand(0, {INF_Z, 0}, {INF_Z, 0}, COST_INF);
            CandidateBundle cInfLoad = makePosCand(0, {INF_Z, 0}, {APC_Z, 0}, COST_INF);
            ServiceFacts loadSf;
            loadSf.serviceKind = ServiceActionKind::Load;
            loadSf.partnerUnitId = 1;
            loadSf.partnerKnowledgeIndex = 1;
            loadSf.transportSlotsAvailable = 1;
            cInfLoad.bundle.components.push_back(serviceComponent(loadSf));
            CandidateBundle cApcWait = makePosCand(1, {APC_Z, 0}, {APC_Z, 0}, COST_APC_Z);
            const auto field = PropertyStockDiagnosticFixture::line({
                .width = W_Z, .horizon = HORIZON_STD, .points = CAP_POINTS, .rate = CAP_FULL,
                .movementPoints = MP_INF, .rowX = INF_Z, .carried = 0,
                .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                .columns = {{.x = HQ_Z, .income = 0, .owner = OwnerSign::Enemy}}});
            const auto built = buildProb(
                sess,
                {{ID_INF_Z, {INF_Z, 0}}, {ID_APC_Z, {APC_Z, 0}}, {ID_EFAR_Z, {HQ_Z, 1}}},
                {{0, ID_INF_Z, {cInfWait, cInfLoad}}, {1, ID_APC_Z, {cApcWait}}},
                {0, NO_STOCK_ROW});
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_Z, H_Z, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            const UnifiedTeamScore walkSc = ev.evaluate(std::array<int, 2>{0, 0});
            const UnifiedTeamScore loadSc = ev.evaluate(std::array<int, 2>{1, 0});
            return {walkSc, loadSc};
        }

        struct LawYDistances
        {
            int d6{0};
            int d4{0};
            int d1{0};
            int d0{0};
        };

        LawYDistances evalLawYSubTurnGeo(std::uint64_t sess)
        {
            static constexpr int W_Y = 18, H_Y = 2, EMB_Y = 6, CITY_Y = 17, MID_X = 2, NEAR_X = 5;
            static constexpr qint32 ID_APC_Y = 7976, ID_INF_Y = 7977;
            static constexpr MilliFunds COST_APC_Y = 5'000'000;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_Y; loc->height = H_Y;
            loc->grids = {makeGrid(W_Y, H_Y, [](int, int) { return 1; })};
            auto pApc = makePawn(ID_APC_Y, {0, 0}, MP_TANK, COST_APC_Y, false, false, 0, 0);
            pApc.hasNativeWeapon = false; pApc.transportCapacity = true; pApc.loadingPlace = 1;
            pApc.compatiblePassengerKis = {1};
            auto pInf = makePawn(ID_INF_Y, {EMB_Y, 0}, MP_INF, COST_INF, false, false, 0, 0);
            pInf.capper = true; pInf.hasNativeWeapon = false;
            loc->units = {pApc, pInf};
            loc->transportLoadTerrainMask[0] = std::vector<std::uint8_t>(static_cast<std::size_t>(W_Y * H_Y), 0);
            loc->transportLoadTerrainMask[0][static_cast<std::size_t>(EMB_Y)] = 1;
            loc->transportUnloadTerrainMask[0] = std::vector<std::uint8_t>(static_cast<std::size_t>(W_Y * H_Y), 1);
            KnownUnit kInf = makeKnown({EMB_Y, 0}, 0, MP_INF, 0, 0, false, false, false);
            kInf.canCapture = true; kInf.captureRate = CAP_FULL;
            const auto k = BattlefieldKnowledge::forTest(W_Y, H_Y, {
                makeKnown({0, 0}, 0, MP_TANK, 0, 0, false, false, false), kInf});
            const std::vector<PropertyFacts> props{makeProp(CITY_Y, 0, NO_OWNER)};
            const auto field = makeEmptyField(W_Y);
            const auto built = buildProb(
                sess, {{ID_APC_Y, {0, 0}}, {ID_INF_Y, {EMB_Y, 0}}},
                {{0, ID_APC_Y, {makePosCand(0, {0, 0}, {0, 0}, COST_APC_Y)}},
                 {1, ID_INF_Y, {makePosCand(1, {EMB_Y, 0}, {EMB_Y, 0}, COST_INF)}}},
                {NO_STOCK_ROW, NO_STOCK_ROW});
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_Y, H_Y, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            return {
                ev.transportObjectivePathDistance(0, {0, 0}, false),
                ev.transportObjectivePathDistance(0, {MID_X, 0}, false),
                ev.transportObjectivePathDistance(0, {NEAR_X, 0}, false),
                ev.transportObjectivePathDistance(0, {EMB_Y, 0}, false),
            };
        }

        MilliFunds evalLawZZeroProdEnemyTownTr(std::uint64_t sess)
        {
            static constexpr int W_ZT = 12, H_ZT = 2, TOWN_ZT = 10;
            static constexpr qint32 ID_APC_ZT = 7986, ID_INF_ZT = 7987;
            static constexpr MilliFunds COST_APC_ZT = 5'000'000;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_ZT; loc->height = H_ZT;
            loc->grids = {makeGrid(W_ZT, H_ZT, [](int, int) { return 1; })};
            auto pApc = makePawn(ID_APC_ZT, {0, 0}, MP_TANK, COST_APC_ZT, false, false, 0, 0);
            pApc.hasNativeWeapon = false; pApc.transportCapacity = true; pApc.loadingPlace = 1;
            pApc.loadedUnitCount = 1; pApc.loadedCargoKis = {1};
            auto pInf = makePawn(ID_INF_ZT, INVALID_TILE, MP_INF, COST_INF, false, false, 0, 0);
            pInf.present = false; pInf.capper = true; pInf.hasNativeWeapon = false; pInf.carrierKnowledgeIndex = 0;
            loc->units = {pApc, pInf};
            loc->transportUnloadTerrainMask[0] = std::vector<std::uint8_t>(static_cast<std::size_t>(W_ZT * H_ZT), 1);
            KnownUnit kInf = makeKnown({0, 0}, 0, MP_INF, 0, 0, false, false, false);
            kInf.canCapture = true; kInf.captureRate = CAP_FULL;
            const auto k = BattlefieldKnowledge::forTest(W_ZT, H_ZT, {
                makeKnown({0, 0}, 0, MP_TANK, 0, 0, false, false, false), kInf});
            PropertyFacts town = makeProp(TOWN_ZT, 0, 1);
            town.baseIncome = 0; town.incomePerTurn = 0; town.rawIncomePerTurn = RAW_INC;
            const std::vector<PropertyFacts> props{town};
            const auto field = makeEmptyField(W_ZT);
            const auto built = buildProb(
                sess, {{ID_APC_ZT, {0, 0}}},
                {{0, ID_APC_ZT, {makePosCand(0, {0, 0}, {0, 0}, COST_APC_ZT)}}},
                {NO_STOCK_ROW});
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_ZT, H_ZT, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            return ev.evaluate(std::array<int, 1>{0}).transportValue;
        }

        MilliFunds evalLawAASingle(bool withOvermatch, std::uint64_t subSess, bool enemyMirror)
        {
            static constexpr int W_AA = 18, H_AA = 3, HQ_AA = 17, GUARD_AA = 17, CAP_AA_X = 14;
            static constexpr int FT1_AA = 0, FT2_AA = 1, MP_GUARD_AA = 0;
            static constexpr qint32 ID_CAP_AA = 7991, ID_FT1_AA = 7992, ID_FT2_AA = 7993;
            static constexpr qint32 ID_GUARD_AA = 7994, ID_FAR_AA = 7995;
            static constexpr double KILL_DMG_AA = 120.0, CHIP_DMG_AA = 55.0;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_AA; loc->height = H_AA;
            loc->grids = {makeGrid(W_AA, H_AA, [](int, int) { return 1; })};
            auto pCap = makePawn(ID_CAP_AA, {CAP_AA_X, 0}, MP_INF, COST_INF, enemyMirror, false, 0, 0);
            pCap.capper = true; pCap.hasNativeWeapon = false;
            auto pGuard = makePawn(ID_GUARD_AA, {GUARD_AA, 1}, MP_GUARD_AA, COST_TANK, !enemyMirror, false, 0, 0);
            auto pFar = makePawn(ID_FAR_AA, {HQ_AA, 2}, 0, COST_BSHIP, !enemyMirror, false, 0, 0);
            pFar.hasNativeWeapon = false;
            const qint32 capOwner = enemyMirror ? 1 : 0;
            const qint32 defOwner = enemyMirror ? 0 : 1;
            KnownUnit kCap = makeKnown({CAP_AA_X, 0}, capOwner, MP_INF, 0, 0, false, false, false);
            kCap.canCapture = true; kCap.captureRate = CAP_FULL;
            std::vector<KnownUnit> knowns{
                kCap,
                makeKnown({GUARD_AA, 1}, defOwner, MP_GUARD_AA, 1, 1, true, true, false),
                makeKnown({HQ_AA, 2}, defOwner, 0, 0, 0, false, false, false)};
            std::vector<KnownUnitLink> links{
                {ID_CAP_AA, {CAP_AA_X, 0}}, {ID_GUARD_AA, {GUARD_AA, 1}}, {ID_FAR_AA, {HQ_AA, 2}}};
            loc->units = {pCap, pGuard, pFar};
            if (withOvermatch)
            {
                loc->units.push_back(makePawn(ID_FT1_AA, {FT1_AA, 1}, MP_TANK, COST_HTANK, enemyMirror, false, 0, 0));
                loc->units.push_back(makePawn(ID_FT2_AA, {FT2_AA, 1}, MP_TANK, COST_HTANK, enemyMirror, false, 0, 0));
                knowns.push_back(makeKnown({FT1_AA, 1}, capOwner, MP_TANK, 1, 1, true, true, false));
                knowns.push_back(makeKnown({FT2_AA, 1}, capOwner, MP_TANK, 1, 1, true, true, false));
                links.push_back({ID_FT1_AA, {FT1_AA, 1}});
                links.push_back({ID_FT2_AA, {FT2_AA, 1}});
            }
            loc->weapon = [](int a, int d, int dist) {
                if (dist != 1)
                    return 0.0;
                if ((a == IDX_3 || a == IDX_4) && d == 1)
                    return KILL_DMG_AA;
                if (a == 1 && d == 0)
                    return CHIP_DMG_AA;
                return 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W_AA, H_AA, knowns);
            PropertyFacts hq = makeProp(HQ_AA, 0, defOwner, false, ObjectiveKind::Headquarters);
            hq.baseIncome = 0; hq.incomePerTurn = 0; hq.rawIncomePerTurn = RAW_INC;
            const std::vector<PropertyFacts> props{hq};
            const auto field = makeEmptyField(W_AA);
            if (!enemyMirror)
            {
                std::vector<AssignmentActor> actors{
                    {0, ID_CAP_AA, {makePosCand(0, {CAP_AA_X, 0}, {CAP_AA_X, 0}, COST_INF)}}};
                std::vector<int> rows{NO_STOCK_ROW};
                if (withOvermatch)
                {
                    actors.push_back({IDX_3, ID_FT1_AA, {makePosCand(IDX_3, {FT1_AA, 1}, {FT1_AA, 1}, COST_HTANK)}});
                    actors.push_back({IDX_4, ID_FT2_AA, {makePosCand(IDX_4, {FT2_AA, 1}, {FT2_AA, 1}, COST_HTANK)}});
                    rows.push_back(NO_STOCK_ROW);
                    rows.push_back(NO_STOCK_ROW);
                }
                const auto built = buildProb(subSess, links, actors, rows);
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AA, H_AA, loc);
                UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                const std::vector<int> zeros(actors.size(), 0);
                return ev.evaluate(zeros).postReplyStock;
            }
            const auto built = buildProb(
                subSess, links,
                {{1, ID_GUARD_AA, {makePosCand(1, {GUARD_AA, 1}, {GUARD_AA, 1}, COST_TANK)}}},
                {NO_STOCK_ROW});
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AA, H_AA, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, field, props, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            return ev.evaluate(std::array<int, 1>{0}).ownCaptureRisk;
        }

        std::pair<MilliFunds, MilliFunds> evalLawAAPerTurnOvermatch(std::uint64_t sess, bool enemyMirror)
        {
            return {evalLawAASingle(false, sess, enemyMirror),
                    evalLawAASingle(true, sess + 1U, enemyMirror)};
        }

        MilliFunds evalLawABCoverCap(std::uint64_t subSess, int coverCount, bool enemyMirror)
        {
            static constexpr int W_AB = 10, H_AB = 3, TGT_X = 8, COV_NEAR_X = 7, COV_DIAG_X = 6, WALL_EAST_X = 9;
            static constexpr qint32 ID_ATT_AB = 8001, ID_TGT_AB = 8002;
            static constexpr qint32 ID_C1_AB = 8003, ID_C2_AB = 8004, ID_C3_AB = 8005;
            static constexpr MilliFunds COST_MECH_AB = 3'000'000, COST_RKT_AB = 15'000'000;
            static constexpr double KILL_DMG_AB = 120.0;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_AB; loc->height = H_AB;
            loc->grids = {makeGrid(W_AB, H_AB, [](int x, int y) {
                if ((x == TGT_X && (y == 0 || y == 2)) || (x == WALL_EAST_X && y == 1))
                    return 0;
                return 1;
            })};
            const qint32 attOwner = enemyMirror ? 1 : 0;
            const qint32 defOwner = enemyMirror ? 0 : 1;
            auto pAtt = makePawn(ID_ATT_AB, {0, 1}, MP_TANK, COST_MECH_AB, enemyMirror, false, 0, 0);
            auto pTgt = makePawn(ID_TGT_AB, {TGT_X, 1}, 0, COST_RKT_AB, !enemyMirror, false, 0, 0);
            pTgt.hasNativeWeapon = false;
            loc->units = {pAtt, pTgt};
            std::vector<KnownUnit> knowns{
                makeKnown({0, 1}, attOwner, MP_TANK, 1, 1, true, true, false),
                makeKnown({TGT_X, 1}, defOwner, 0, 0, 0, false, false, false)};
            std::vector<KnownUnitLink> links{{ID_ATT_AB, {0, 1}}, {ID_TGT_AB, {TGT_X, 1}}};
            const std::array<std::tuple<qint32, TilePoint, int, int>, IDX_3> covSpecs{{
                {ID_C1_AB, {COV_NEAR_X, 0}, 1, 1},
                {ID_C2_AB, {COV_NEAR_X, 2}, 1, 1},
                {ID_C3_AB, {COV_DIAG_X, 0}, 2, 2}}};
            for (int ci = 0; ci < coverCount; ++ci)
            {
                const auto & [cid, cpos, minR, maxR] = covSpecs[static_cast<std::size_t>(ci)];
                auto pCov = makePawn(cid, cpos, 0, COST_TANK, !enemyMirror, false, 0, 0);
                loc->units.push_back(pCov);
                knowns.push_back(makeKnown(cpos, defOwner, 0, minR, maxR, true, minR == 1, false));
                links.push_back({cid, cpos});
            }
            loc->weapon = [](int a, int d, int dist) {
                if (a == 0 && d == 1 && dist == 1)
                    return KILL_DMG_AB;
                if ((a == 2 || a == IDX_3) && d == 0 && dist == 1)
                    return KILL_DMG_AB;
                if (a == IDX_4 && d == 0 && dist == 2)
                    return KILL_DMG_AB;
                return 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W_AB, H_AB, knowns);
            const auto field = makeEmptyField(W_AB);
            if (!enemyMirror)
            {
                const auto built = buildProb(
                    subSess, links,
                    {{0, ID_ATT_AB, {makePosCand(0, {0, 1}, {0, 1}, COST_MECH_AB)}}},
                    {NO_STOCK_ROW});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AB, H_AB, loc);
                UnifiedTeamEvaluator ev(*built.problem, k, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                return ev.evaluate(std::array<int, 1>{0}).forwardCoverage;
            }
            const auto built = buildProb(
                subSess, links,
                {{1, ID_TGT_AB, {makePosCand(1, {TGT_X, 1}, {TGT_X, 1}, COST_RKT_AB)}}},
                {NO_STOCK_ROW});
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AB, H_AB, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            return ev.evaluate(std::array<int, 1>{0}).forwardCoverage;
        }

        MilliFunds evalLawACIndirectLaterTurn(std::uint64_t subSess, int artX, bool enemyMirror)
        {
            static constexpr int W_AC = 14, H_AC = 3, TGT_X = 13, COV_X = 10;
            static constexpr qint32 ID_ART_AC = 8011, ID_TGT_AC = 8012, ID_COV_AC = 8013;
            static constexpr MilliFunds COST_RKT_AC = 15'000'000;
            static constexpr double KILL_DMG_AC = 120.0;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_AC; loc->height = H_AC;
            loc->grids = {makeGrid(W_AC, H_AC, [](int, int) { return 1; })};
            const qint32 attOwner = enemyMirror ? 1 : 0;
            const qint32 defOwner = enemyMirror ? 0 : 1;
            auto pArt = makePawn(ID_ART_AC, {artX, 1}, MP_ARTY, COST_ARTY, enemyMirror, false, 0, 0);
            auto pTgt = makePawn(ID_TGT_AC, {TGT_X, 1}, 0, COST_RKT_AC, !enemyMirror, false, 0, 0);
            pTgt.hasNativeWeapon = false;
            auto pCov = makePawn(ID_COV_AC, {COV_X, 0}, 0, COST_HTANK, !enemyMirror, false, 0, 0);
            loc->units = {pArt, pTgt, pCov};
            loc->weapon = [](int a, int d, int dist) {
                if (a == 0 && d == 1 && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R)
                    return KILL_DMG_AC;
                if (a == 2 && d == 0 && dist >= 1 && dist <= 2)
                    return KILL_DMG_AC;
                return 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W_AC, H_AC, {
                makeKnown({artX, 1}, attOwner, MP_ARTY, ARTY_MIN_R, ARTY_MAX_R, true, false, false),
                makeKnown({TGT_X, 1}, defOwner, 0, 0, 0, false, false, false),
                makeKnown({COV_X, 0}, defOwner, 0, 1, 2, true, false, false)});
            const std::vector<KnownUnitLink> links{
                {ID_ART_AC, {artX, 1}}, {ID_TGT_AC, {TGT_X, 1}}, {ID_COV_AC, {COV_X, 0}}};
            const auto field = makeEmptyField(W_AC);
            if (!enemyMirror)
            {
                const auto built = buildProb(
                    subSess, links,
                    {{0, ID_ART_AC, {makePosCand(0, {artX, 1}, {artX, 1}, COST_ARTY)}}},
                    {NO_STOCK_ROW});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AC, H_AC, loc);
                UnifiedTeamEvaluator ev(*built.problem, k, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                return ev.evaluate(std::array<int, 1>{0}).forwardCoverage;
            }
            const auto built = buildProb(
                subSess, links,
                {{1, ID_TGT_AC, {makePosCand(1, {TGT_X, 1}, {TGT_X, 1}, COST_RKT_AC)}}},
                {NO_STOCK_ROW});
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AC, H_AC, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            return ev.evaluate(std::array<int, 1>{0}).forwardCoverage;
        }

        MilliFunds evalLawADMultiHopFallback(std::uint64_t subSess, bool enemyMirror)
        {
            static constexpr int W_AD = 10, H_AD = 7, TGT_X = 8, COV_X = 7, WALL_X = 9;
            static constexpr int ROW_A = 0, ROW_CA = 1, ROW_B = 3, ROW_CB = 4, ROW_C = 6;
            static constexpr qint32 ID_T = 8021, ID_S = 8022, ID_A = 8023, ID_B = 8024, ID_C = 8025;
            static constexpr qint32 ID_CA = 8026, ID_CB = 8027;
            static constexpr MilliFunds COST_A = 15'000'000, COST_B = 12'000'000, COST_C = 5'000'000;
            static constexpr double DMG_TA = 60.0, DMG_KILL = 120.0, DMG_CA = 56.25, DMG_CB = 81.25;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_AD; loc->height = H_AD;
            loc->grids = {makeGrid(W_AD, H_AD, [](int x, int y) {
                if (x == WALL_X)
                    return 0;
                if (x == TGT_X && y != ROW_A && y != ROW_B && y != ROW_C)
                    return 0;
                return 1;
            })};
            const qint32 attOwner = enemyMirror ? 1 : 0;
            const qint32 defOwner = enemyMirror ? 0 : 1;
            auto pT = makePawn(ID_T, {0, ROW_A}, MP_TANK, COST_HTANK, enemyMirror, false, 0, 0);
            auto pS = makePawn(ID_S, {0, ROW_B}, MP_TANK, COST_HTANK, enemyMirror, false, 0, 0);
            auto pA = makePawn(ID_A, {TGT_X, ROW_A}, 0, COST_A, !enemyMirror, false, 0, 0);
            auto pB = makePawn(ID_B, {TGT_X, ROW_B}, 0, COST_B, !enemyMirror, false, 0, 0);
            auto pC = makePawn(ID_C, {TGT_X, ROW_C}, 0, COST_C, !enemyMirror, false, 0, 0);
            auto pCa = makePawn(ID_CA, {COV_X, ROW_CA}, 0, COST_TANK, !enemyMirror, false, 0, 0);
            auto pCb = makePawn(ID_CB, {COV_X, ROW_CB}, 0, COST_TANK, !enemyMirror, false, 0, 0);
            pA.hasNativeWeapon = false; pB.hasNativeWeapon = false; pC.hasNativeWeapon = false;
            loc->units = {pT, pS, pA, pB, pC, pCa, pCb};
            static constexpr int KI_C = 4, KI_CA = 5, KI_CB = 6;
            loc->weapon = [](int a, int d, int dist) {
                if (dist != 1)
                    return 0.0;
                if (a == 0 && d == 2)
                    return DMG_TA;
                if (a == 1 && (d == 2 || d == IDX_3 || d == KI_C))
                    return DMG_KILL;
                if (a == KI_CA && d == 1)
                    return DMG_CA;
                if (a == KI_CB && d == 1)
                    return DMG_CB;
                return 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W_AD, H_AD, {
                makeKnown({0, ROW_A}, attOwner, MP_TANK, 1, 1, true, true, false),
                makeKnown({0, ROW_B}, attOwner, MP_TANK, 1, 1, true, true, false),
                makeKnown({TGT_X, ROW_A}, defOwner, 0, 0, 0, false, false, false),
                makeKnown({TGT_X, ROW_B}, defOwner, 0, 0, 0, false, false, false),
                makeKnown({TGT_X, ROW_C}, defOwner, 0, 0, 0, false, false, false),
                makeKnown({COV_X, ROW_CA}, defOwner, 0, 1, 1, true, true, false),
                makeKnown({COV_X, ROW_CB}, defOwner, 0, 1, 1, true, true, false)});
            const std::vector<KnownUnitLink> links{
                {ID_T, {0, ROW_A}}, {ID_S, {0, ROW_B}}, {ID_A, {TGT_X, ROW_A}}, {ID_B, {TGT_X, ROW_B}},
                {ID_C, {TGT_X, ROW_C}}, {ID_CA, {COV_X, ROW_CA}}, {ID_CB, {COV_X, ROW_CB}}};
            const auto field = makeEmptyField(W_AD);
            if (!enemyMirror)
            {
                const auto built = buildProb(
                    subSess, links,
                    {{0, ID_T, {makePosCand(0, {0, ROW_A}, {0, ROW_A}, COST_HTANK)}},
                     {1, ID_S, {makePosCand(1, {0, ROW_B}, {0, ROW_B}, COST_HTANK)}}},
                    {NO_STOCK_ROW, NO_STOCK_ROW});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AD, H_AD, loc);
                UnifiedTeamEvaluator ev(*built.problem, k, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                return ev.evaluate(std::array<int, 2>{0, 0}).forwardCoverage;
            }
            const auto built = buildProb(
                subSess, links,
                {{2, ID_A, {makePosCand(2, {TGT_X, ROW_A}, {TGT_X, ROW_A}, COST_A)}}},
                {NO_STOCK_ROW});
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AD, H_AD, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            return ev.evaluate(std::array<int, 1>{0}).forwardCoverage;
        }

        MilliFunds evalLawADPenalizedYield(std::uint64_t subSess, bool withStealer, bool enemyMirror)
        {
            static constexpr int W_AD = 11, H_AD = 5, TGT_X = 9, COV_X = 8, WALL_X = 10;
            static constexpr int ROW_A = 0, ROW_CA = 1, ROW_CB = 3, ROW_B = 4;
            static constexpr qint32 ID_A = 8031, ID_B = 8032, ID_CA = 8033, ID_CB = 8034;
            static constexpr qint32 ID_S2 = 8035, ID_S3 = 8036, ID_S4 = 8037, ID_S1 = 8038;
            static constexpr MilliFunds COST_A = 15'000'000;
            static constexpr double DMG_S2A = 80.0, DMG_S34B = 40.0, DMG_S1A = 120.0, DMG_COV = 75.0;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_AD; loc->height = H_AD;
            loc->grids = {makeGrid(W_AD, H_AD, [](int x, int y) {
                if (x == WALL_X)
                    return 0;
                if (x == TGT_X && y != ROW_A && y != ROW_B)
                    return 0;
                return 1;
            })};
            const qint32 attOwner = enemyMirror ? 1 : 0;
            const qint32 defOwner = enemyMirror ? 0 : 1;
            auto pA = makePawn(ID_A, {TGT_X, ROW_A}, 0, COST_A, !enemyMirror, false, 0, 0);
            auto pB = makePawn(ID_B, {TGT_X, ROW_B}, 0, COST_BSHIP, !enemyMirror, false, 0, 0);
            auto pCa = makePawn(ID_CA, {COV_X, ROW_CA}, 0, COST_TANK, !enemyMirror, false, 0, 0);
            auto pCb = makePawn(ID_CB, {COV_X, ROW_CB}, 0, COST_TANK, !enemyMirror, false, 0, 0);
            pA.hasNativeWeapon = false; pB.hasNativeWeapon = false;
            auto pS2 = makePawn(ID_S2, {0, ROW_A}, MP_TANK, COST_TANK, enemyMirror, false, 0, 0);
            auto pS3 = makePawn(ID_S3, {0, ROW_B}, MP_TANK, COST_HTANK, enemyMirror, false, 0, 0);
            auto pS4 = makePawn(ID_S4, {1, ROW_B}, MP_TANK, COST_HTANK, enemyMirror, false, 0, 0);
            loc->units = {pA, pB, pCa, pCb, pS2, pS3, pS4};
            std::vector<KnownUnit> knowns{
                makeKnown({TGT_X, ROW_A}, defOwner, 0, 0, 0, false, false, false),
                makeKnown({TGT_X, ROW_B}, defOwner, 0, 0, 0, false, false, false),
                makeKnown({COV_X, ROW_CA}, defOwner, 0, 1, 1, true, true, false),
                makeKnown({COV_X, ROW_CB}, defOwner, 0, 1, 1, true, true, false),
                makeKnown({0, ROW_A}, attOwner, MP_TANK, 1, 1, true, true, false),
                makeKnown({0, ROW_B}, attOwner, MP_TANK, 1, 1, true, true, false),
                makeKnown({1, ROW_B}, attOwner, MP_TANK, 1, 1, true, true, false)};
            std::vector<KnownUnitLink> links{
                {ID_A, {TGT_X, ROW_A}}, {ID_B, {TGT_X, ROW_B}}, {ID_CA, {COV_X, ROW_CA}}, {ID_CB, {COV_X, ROW_CB}},
                {ID_S2, {0, ROW_A}}, {ID_S3, {0, ROW_B}}, {ID_S4, {1, ROW_B}}};
            if (withStealer)
            {
                loc->units.push_back(makePawn(ID_S1, {1, ROW_A}, MP_TANK, COST_HTANK, enemyMirror, false, 0, 0));
                knowns.push_back(makeKnown({1, ROW_A}, attOwner, MP_TANK, 1, 1, true, true, false));
                links.push_back({ID_S1, {1, ROW_A}});
            }
            static constexpr int KI_S2 = 4, KI_S3 = 5, KI_S4 = 6, KI_S1 = 7;
            loc->weapon = [](int a, int d, int dist) {
                if (dist != 1)
                    return 0.0;
                if (a == KI_S2 && d == 0)
                    return DMG_S2A;
                if ((a == KI_S3 || a == KI_S4) && d == 1)
                    return DMG_S34B;
                if (a == KI_S1 && d == 0)
                    return DMG_S1A;
                if (a == 2 && d == KI_S1)
                    return DMG_COV;
                if (a == IDX_3 && (d == KI_S3 || d == KI_S4))
                    return DMG_COV;
                return 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W_AD, H_AD, knowns);
            const auto field = makeEmptyField(W_AD);
            if (!enemyMirror)
            {
                std::vector<AssignmentActor> actors{
                    {KI_S2, ID_S2, {makePosCand(KI_S2, {0, ROW_A}, {0, ROW_A}, COST_TANK)}},
                    {KI_S3, ID_S3, {makePosCand(KI_S3, {0, ROW_B}, {0, ROW_B}, COST_HTANK)}},
                    {KI_S4, ID_S4, {makePosCand(KI_S4, {1, ROW_B}, {1, ROW_B}, COST_HTANK)}}};
                std::vector<int> rows{NO_STOCK_ROW, NO_STOCK_ROW, NO_STOCK_ROW};
                if (withStealer)
                {
                    actors.push_back({KI_S1, ID_S1, {makePosCand(KI_S1, {1, ROW_A}, {1, ROW_A}, COST_HTANK)}});
                    rows.push_back(NO_STOCK_ROW);
                }
                const auto built = buildProb(subSess, links, actors, rows);
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AD, H_AD, loc);
                UnifiedTeamEvaluator ev(*built.problem, k, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                const std::vector<int> zeros(actors.size(), 0);
                return ev.evaluate(zeros).forwardCoverage;
            }
            const auto built = buildProb(
                subSess, links,
                {{0, ID_A, {makePosCand(0, {TGT_X, ROW_A}, {TGT_X, ROW_A}, COST_A)}}},
                {NO_STOCK_ROW});
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AD, H_AD, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            return ev.evaluate(std::array<int, 1>{0}).forwardCoverage;
        }

        F1RetaliationResult evalLawAEOrderInvariance(std::uint64_t subSess, bool reverseShots)
        {
            static constexpr int W_AE = 8, H_AE = 3, BAIT_X = 6, RET_X = 2, EN_X = 5, HALF_STEPS = 5;
            static constexpr qint32 ID_BAIT = 8041, ID_RET = 8042, ID_LOW = 8043, ID_HIGH = 8044;
            static constexpr MilliFunds COST_LOW = 7'000'000, COST_HIGH = 28'000'000, STAKE_AE = 500'000;
            static constexpr double DMG_HALF = 50.0;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_AE; loc->height = H_AE;
            loc->grids = {makeGrid(W_AE, H_AE, [](int, int) { return 1; })};
            auto pBait = makePawn(ID_BAIT, {BAIT_X, 1}, 0, COST_INF, false, false, 0, 0);
            pBait.hasNativeWeapon = false;
            auto pRet = makePawn(ID_RET, {RET_X, 1}, 0, COST_HTANK, false, false, 0, 0);
            auto pLow = makePawn(ID_LOW, {EN_X, 0}, 0, COST_LOW, true, false, 0, 0);
            auto pHigh = makePawn(ID_HIGH, {EN_X, 2}, 0, COST_HIGH, true, false, 0, 0);
            loc->units = {pBait, pRet, pLow, pHigh};
            loc->weapon = [](int a, int d, int dist) {
                if (a == 1 && (d == 2 || d == IDX_3) && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R + 2)
                    return DMG_HALF;
                return 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W_AE, H_AE, {
                makeKnown({BAIT_X, 1}, 0, 0, 0, 0, false, false, false),
                makeKnown({RET_X, 1}, 0, 0, ARTY_MIN_R, ARTY_MAX_R + 2, true, false, false),
                makeKnown({EN_X, 0}, 1, 0, 1, 1, true, true, false),
                makeKnown({EN_X, 2}, 1, 0, 1, 1, true, true, false)});
            const auto built = buildProb(
                subSess,
                {{ID_BAIT, {BAIT_X, 1}}, {ID_RET, {RET_X, 1}}, {ID_LOW, {EN_X, 0}}, {ID_HIGH, {EN_X, 2}}},
                {{0, ID_BAIT, {makePosCand(0, {BAIT_X, 1}, {BAIT_X, 1}, COST_INF)}},
                 {1, ID_RET, {makePosCand(1, {RET_X, 1}, {RET_X, 1}, COST_HTANK)}}},
                {NO_STOCK_ROW, NO_STOCK_ROW});
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AE, H_AE, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W_AE), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            ReplyPassEvaluation eval;
            eval.actors = {
                {.actorSlot = 0, .engineUnitId = ID_BAIT, .candidateIndex = 0, .dayStartSteps = UNIT_HP_STEPS,
                 .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = HALF_STEPS},
                {.actorSlot = 1, .engineUnitId = ID_RET, .candidateIndex = 0, .dayStartSteps = UNIT_HP_STEPS,
                 .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = UNIT_HP_STEPS}};
            const ReplyPassShot sLow{
                .shooterIndex = 2, .target = 0, .hpStepsBefore = UNIT_HP_STEPS, .hpStepsAfter = HALF_STEPS,
                .counterCapital = 0, .firingTile = {EN_X, 0}, .realBefore = static_cast<double>(UNIT_HP_STEPS),
                .realAfter = static_cast<double>(HALF_STEPS), .targetCapital = STAKE_AE, .targetKnowledge = 0};
            const ReplyPassShot sHigh{
                .shooterIndex = IDX_3, .target = 0, .hpStepsBefore = UNIT_HP_STEPS, .hpStepsAfter = HALF_STEPS,
                .counterCapital = 0, .firingTile = {EN_X, 2}, .realBefore = static_cast<double>(UNIT_HP_STEPS),
                .realAfter = static_cast<double>(HALF_STEPS), .targetCapital = STAKE_AE, .targetKnowledge = 0};
            eval.shots = reverseShots ? std::vector<ReplyPassShot>{sHigh, sLow} : std::vector<ReplyPassShot>{sLow, sHigh};
            return ev.testF1RetaliationResult(eval);
        }

        F1RetaliationResult evalLawAEBipartiteSwap(std::uint64_t subSess, bool partialCapCase, bool reverseShots)
        {
            static constexpr int W_AE = 9, H_AE = 3, BAIT_X = 7, R1_X = 2, R2_X = 1, EN_X = 5, HALF_STEPS = 5;
            static constexpr qint32 ID_BAIT = 8051, ID_R1 = 8052, ID_R2 = 8053, ID_A = 8054, ID_B = 8055;
            static constexpr MilliFunds COST_A_FULL = 8'000'000, COST_B_FULL = 7'500'000;
            static constexpr MilliFunds COST_A_PART = 10'000'000, COST_B_PART = 37'500'000;
            static constexpr MilliFunds STAKE_HIGH = 20'000'000;
            static constexpr double DMG_100 = 100.0, DMG_90 = 90.0, DMG_80 = 80.0, DMG_70 = 70.0, DMG_20 = 20.0;
            const MilliFunds costA = partialCapCase ? COST_A_PART : COST_A_FULL;
            const MilliFunds costB = partialCapCase ? COST_B_PART : COST_B_FULL;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_AE; loc->height = H_AE;
            loc->grids = {makeGrid(W_AE, H_AE, [](int, int) { return 1; })};
            auto pBait = makePawn(ID_BAIT, {BAIT_X, 1}, 0, COST_INF, false, false, 0, 0);
            pBait.hasNativeWeapon = false;
            auto pR1 = makePawn(ID_R1, {R1_X, 1}, 0, COST_HTANK, false, false, 0, 0);
            auto pR2 = makePawn(ID_R2, {R2_X, 0}, 0, COST_HTANK, false, false, 0, 0);
            auto pA = makePawn(ID_A, {EN_X, 0}, 0, costA, true, false, 0, 0);
            auto pB = makePawn(ID_B, {EN_X, 2}, 0, costB, true, false, 0, 0);
            loc->units = {pBait, pR1, pR2, pA, pB};
            loc->weapon = [partialCapCase](int a, int d, int dist) {
                if (dist < ARTY_MIN_R || dist > ARTY_MAX_R + 2)
                    return 0.0;
                if (a == 1 && d == IDX_3)
                    return partialCapCase ? DMG_80 : DMG_100;
                if (a == 1 && d == IDX_4)
                    return partialCapCase ? DMG_20 : DMG_100;
                if (a == 2 && d == IDX_3)
                    return partialCapCase ? DMG_70 : DMG_90;
                return 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W_AE, H_AE, {
                makeKnown({BAIT_X, 1}, 0, 0, 0, 0, false, false, false),
                makeKnown({R1_X, 1}, 0, 0, ARTY_MIN_R, ARTY_MAX_R + 2, true, false, false),
                makeKnown({R2_X, 0}, 0, 0, ARTY_MIN_R, ARTY_MAX_R + 2, true, false, false),
                makeKnown({EN_X, 0}, 1, 0, 1, 1, true, true, false),
                makeKnown({EN_X, 2}, 1, 0, 1, 1, true, true, false)});
            const auto built = buildProb(
                subSess,
                {{ID_BAIT, {BAIT_X, 1}}, {ID_R1, {R1_X, 1}}, {ID_R2, {R2_X, 0}}, {ID_A, {EN_X, 0}}, {ID_B, {EN_X, 2}}},
                {{0, ID_BAIT, {makePosCand(0, {BAIT_X, 1}, {BAIT_X, 1}, COST_INF)}},
                 {1, ID_R1, {makePosCand(1, {R1_X, 1}, {R1_X, 1}, COST_HTANK)}},
                 {2, ID_R2, {makePosCand(2, {R2_X, 0}, {R2_X, 0}, COST_HTANK)}}},
                {NO_STOCK_ROW, NO_STOCK_ROW, NO_STOCK_ROW});
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AE, H_AE, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W_AE), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            ReplyPassEvaluation eval;
            eval.actors = {
                {.actorSlot = 0, .engineUnitId = ID_BAIT, .candidateIndex = 0, .dayStartSteps = UNIT_HP_STEPS,
                 .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = HALF_STEPS},
                {.actorSlot = 1, .engineUnitId = ID_R1, .candidateIndex = 0, .dayStartSteps = UNIT_HP_STEPS,
                 .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = UNIT_HP_STEPS},
                {.actorSlot = 2, .engineUnitId = ID_R2, .candidateIndex = 0, .dayStartSteps = UNIT_HP_STEPS,
                 .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = UNIT_HP_STEPS}};
            const ReplyPassShot sA{
                .shooterIndex = IDX_3, .target = 0, .hpStepsBefore = UNIT_HP_STEPS, .hpStepsAfter = HALF_STEPS,
                .counterCapital = 0, .firingTile = {EN_X, 0}, .realBefore = static_cast<double>(UNIT_HP_STEPS),
                .realAfter = static_cast<double>(HALF_STEPS), .targetCapital = STAKE_HIGH, .targetKnowledge = 0};
            const ReplyPassShot sB{
                .shooterIndex = IDX_4, .target = 0, .hpStepsBefore = UNIT_HP_STEPS, .hpStepsAfter = HALF_STEPS,
                .counterCapital = 0, .firingTile = {EN_X, 2}, .realBefore = static_cast<double>(UNIT_HP_STEPS),
                .realAfter = static_cast<double>(HALF_STEPS), .targetCapital = STAKE_HIGH, .targetKnowledge = 0};
            eval.shots = reverseShots ? std::vector<ReplyPassShot>{sB, sA} : std::vector<ReplyPassShot>{sA, sB};
            return ev.testF1RetaliationResult(eval);
        }

        F1RetaliationResult evalLawAEThreeHopAndThreeCycle(std::uint64_t subSess, bool threeCycleCase, bool reverseShots)
        {
            static constexpr int W_AE3 = 9, H_AE3 = 3, BAIT_X = 7, R_X = 2, EN_X = 5, HALF_STEPS = 5;
            static constexpr int IDX_R3 = 3, IDX_A = 4, IDX_B = 5, IDX_C = 6;
            static constexpr qint32 ID_BAIT = 8066, ID_R1 = 8067, ID_R2 = 8068, ID_R3 = 8069;
            static constexpr qint32 ID_A = 8070, ID_B = 8071, ID_C = 8072;
            static constexpr MilliFunds COST_TGT = 10'000'000, STAKE_HIGH = 20'000'000;
            static constexpr double DMG_100 = 100.0, DMG_95 = 95.0, DMG_94 = 94.0, DMG_90 = 90.0, DMG_80 = 80.0, DMG_50 = 50.0;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_AE3; loc->height = H_AE3;
            loc->grids = {makeGrid(W_AE3, H_AE3, [](int, int) { return 1; })};
            auto pBait = makePawn(ID_BAIT, {BAIT_X, 1}, 0, COST_INF, false, false, 0, 0);
            pBait.hasNativeWeapon = false;
            auto pR1 = makePawn(ID_R1, {R_X, 0}, 0, COST_HTANK, false, false, 0, 0);
            auto pR2 = makePawn(ID_R2, {R_X, 1}, 0, COST_HTANK, false, false, 0, 0);
            auto pR3 = makePawn(ID_R3, {R_X, 2}, 0, COST_HTANK, false, false, 0, 0);
            auto pA = makePawn(ID_A, {EN_X, 0}, 0, COST_TGT, true, false, 0, 0);
            auto pB = makePawn(ID_B, {EN_X, 1}, 0, COST_TGT, true, false, 0, 0);
            auto pC = makePawn(ID_C, {EN_X, 2}, 0, COST_TGT, true, false, 0, 0);
            loc->units = {pBait, pR1, pR2, pR3, pA, pB, pC};
            loc->weapon = [threeCycleCase](int a, int d, int dist) {
                if (dist < ARTY_MIN_R || dist > ARTY_MAX_R + 2)
                    return 0.0;
                if (a == 1 && d == IDX_A)
                    return DMG_100;
                if (a == 1 && d == IDX_B)
                    return threeCycleCase ? DMG_90 : DMG_80;
                if (a == 2 && d == IDX_B)
                    return DMG_95;
                if (a == 2 && d == IDX_C)
                    return threeCycleCase ? DMG_90 : DMG_80;
                if (a == IDX_R3 && d == IDX_A)
                    return threeCycleCase ? DMG_94 : DMG_90;
                if (threeCycleCase && a == IDX_R3 && d == IDX_C)
                    return DMG_50;
                return 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W_AE3, H_AE3, {
                makeKnown({BAIT_X, 1}, 0, 0, 0, 0, false, false, false),
                makeKnown({R_X, 0}, 0, 0, ARTY_MIN_R, ARTY_MAX_R + 2, true, false, false),
                makeKnown({R_X, 1}, 0, 0, ARTY_MIN_R, ARTY_MAX_R + 2, true, false, false),
                makeKnown({R_X, 2}, 0, 0, ARTY_MIN_R, ARTY_MAX_R + 2, true, false, false),
                makeKnown({EN_X, 0}, 1, 0, 1, 1, true, true, false),
                makeKnown({EN_X, 1}, 1, 0, 1, 1, true, true, false),
                makeKnown({EN_X, 2}, 1, 0, 1, 1, true, true, false)});
            const auto built = buildProb(
                subSess,
                {{ID_BAIT, {BAIT_X, 1}}, {ID_R1, {R_X, 0}}, {ID_R2, {R_X, 1}}, {ID_R3, {R_X, 2}},
                 {ID_A, {EN_X, 0}}, {ID_B, {EN_X, 1}}, {ID_C, {EN_X, 2}}},
                {{0, ID_BAIT, {makePosCand(0, {BAIT_X, 1}, {BAIT_X, 1}, COST_INF)}},
                 {1, ID_R1, {makePosCand(1, {R_X, 0}, {R_X, 0}, COST_HTANK)}},
                 {2, ID_R2, {makePosCand(2, {R_X, 1}, {R_X, 1}, COST_HTANK)}},
                 {IDX_R3, ID_R3, {makePosCand(IDX_R3, {R_X, 2}, {R_X, 2}, COST_HTANK)}}},
                {NO_STOCK_ROW, NO_STOCK_ROW, NO_STOCK_ROW, NO_STOCK_ROW});
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AE3, H_AE3, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W_AE3), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            ReplyPassEvaluation eval;
            eval.actors = {
                {.actorSlot = 0, .engineUnitId = ID_BAIT, .candidateIndex = 0, .dayStartSteps = UNIT_HP_STEPS,
                 .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = HALF_STEPS},
                {.actorSlot = 1, .engineUnitId = ID_R1, .candidateIndex = 0, .dayStartSteps = UNIT_HP_STEPS,
                 .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = UNIT_HP_STEPS},
                {.actorSlot = 2, .engineUnitId = ID_R2, .candidateIndex = 0, .dayStartSteps = UNIT_HP_STEPS,
                 .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = UNIT_HP_STEPS},
                {.actorSlot = IDX_R3, .engineUnitId = ID_R3, .candidateIndex = 0, .dayStartSteps = UNIT_HP_STEPS,
                 .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = UNIT_HP_STEPS}};
            const ReplyPassShot sA{
                .shooterIndex = IDX_A, .target = 0, .hpStepsBefore = UNIT_HP_STEPS, .hpStepsAfter = HALF_STEPS,
                .counterCapital = 0, .firingTile = {EN_X, 0}, .realBefore = static_cast<double>(UNIT_HP_STEPS),
                .realAfter = static_cast<double>(HALF_STEPS), .targetCapital = STAKE_HIGH, .targetKnowledge = 0};
            const ReplyPassShot sB{
                .shooterIndex = IDX_B, .target = 0, .hpStepsBefore = UNIT_HP_STEPS, .hpStepsAfter = HALF_STEPS,
                .counterCapital = 0, .firingTile = {EN_X, 1}, .realBefore = static_cast<double>(UNIT_HP_STEPS),
                .realAfter = static_cast<double>(HALF_STEPS), .targetCapital = STAKE_HIGH, .targetKnowledge = 0};
            const ReplyPassShot sC{
                .shooterIndex = IDX_C, .target = 0, .hpStepsBefore = UNIT_HP_STEPS, .hpStepsAfter = HALF_STEPS,
                .counterCapital = 0, .firingTile = {EN_X, 2}, .realBefore = static_cast<double>(UNIT_HP_STEPS),
                .realAfter = static_cast<double>(HALF_STEPS), .targetCapital = STAKE_HIGH, .targetKnowledge = 0};
            eval.shots = reverseShots ? std::vector<ReplyPassShot>{sC, sB, sA} : std::vector<ReplyPassShot>{sA, sB, sC};
            return ev.testF1RetaliationResult(eval);
        }

        F1RetaliationResult evalLawAEFocusFire(std::uint64_t subSess, bool reverseShots)
        {
            static constexpr int W_AE = 9, H_AE = 3, BAIT_X = 7, R1_X = 2, R2_X = 2, EN_X = 5, HALF_STEPS = 5;
            static constexpr qint32 ID_BAIT = 8061, ID_R1 = 8062, ID_R2 = 8063, ID_A = 8064, ID_B = 8065;
            static constexpr MilliFunds COST_A = 16'000'000, COST_B = 2'000'000, STAKE_HIGH = 15'000'000;
            static constexpr double DMG_R1A = 50.0, DMG_R2A = 40.0, DMG_R2B = 50.0;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_AE; loc->height = H_AE;
            loc->grids = {makeGrid(W_AE, H_AE, [](int, int) { return 1; })};
            auto pBait = makePawn(ID_BAIT, {BAIT_X, 1}, 0, COST_INF, false, false, 0, 0);
            pBait.hasNativeWeapon = false;
            auto pR1 = makePawn(ID_R1, {R1_X, 0}, 0, COST_HTANK, false, false, 0, 0);
            auto pR2 = makePawn(ID_R2, {R2_X, 2}, 0, COST_HTANK, false, false, 0, 0);
            auto pA = makePawn(ID_A, {EN_X, 0}, 0, COST_A, true, false, 0, 0);
            auto pB = makePawn(ID_B, {EN_X, 2}, 0, COST_B, true, false, 0, 0);
            loc->units = {pBait, pR1, pR2, pA, pB};
            loc->weapon = [](int a, int d, int dist) {
                if (dist < ARTY_MIN_R || dist > ARTY_MAX_R + 2)
                    return 0.0;
                if (a == 1 && d == IDX_3)
                    return DMG_R1A;
                if (a == 2 && d == IDX_3)
                    return DMG_R2A;
                if (a == 2 && d == IDX_4)
                    return DMG_R2B;
                return 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W_AE, H_AE, {
                makeKnown({BAIT_X, 1}, 0, 0, 0, 0, false, false, false),
                makeKnown({R1_X, 0}, 0, 0, ARTY_MIN_R, ARTY_MAX_R + 2, true, false, false),
                makeKnown({R2_X, 2}, 0, 0, ARTY_MIN_R, ARTY_MAX_R + 2, true, false, false),
                makeKnown({EN_X, 0}, 1, 0, 1, 1, true, true, false),
                makeKnown({EN_X, 2}, 1, 0, 1, 1, true, true, false)});
            const auto built = buildProb(
                subSess,
                {{ID_BAIT, {BAIT_X, 1}}, {ID_R1, {R1_X, 0}}, {ID_R2, {R2_X, 2}}, {ID_A, {EN_X, 0}}, {ID_B, {EN_X, 2}}},
                {{0, ID_BAIT, {makePosCand(0, {BAIT_X, 1}, {BAIT_X, 1}, COST_INF)}},
                 {1, ID_R1, {makePosCand(1, {R1_X, 0}, {R1_X, 0}, COST_HTANK)}},
                 {2, ID_R2, {makePosCand(2, {R2_X, 2}, {R2_X, 2}, COST_HTANK)}}},
                {NO_STOCK_ROW, NO_STOCK_ROW, NO_STOCK_ROW});
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AE, H_AE, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W_AE), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            ReplyPassEvaluation eval;
            eval.actors = {
                {.actorSlot = 0, .engineUnitId = ID_BAIT, .candidateIndex = 0, .dayStartSteps = UNIT_HP_STEPS,
                 .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = HALF_STEPS},
                {.actorSlot = 1, .engineUnitId = ID_R1, .candidateIndex = 0, .dayStartSteps = UNIT_HP_STEPS,
                 .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = UNIT_HP_STEPS},
                {.actorSlot = 2, .engineUnitId = ID_R2, .candidateIndex = 0, .dayStartSteps = UNIT_HP_STEPS,
                 .stepsAfterOwnActions = UNIT_HP_STEPS, .stepsAfterReply = UNIT_HP_STEPS}};
            const ReplyPassShot sA{
                .shooterIndex = IDX_3, .target = 0, .hpStepsBefore = UNIT_HP_STEPS, .hpStepsAfter = HALF_STEPS,
                .counterCapital = 0, .firingTile = {EN_X, 0}, .realBefore = static_cast<double>(UNIT_HP_STEPS),
                .realAfter = static_cast<double>(HALF_STEPS), .targetCapital = STAKE_HIGH, .targetKnowledge = 0};
            const ReplyPassShot sB{
                .shooterIndex = IDX_4, .target = 0, .hpStepsBefore = UNIT_HP_STEPS, .hpStepsAfter = HALF_STEPS,
                .counterCapital = 0, .firingTile = {EN_X, 2}, .realBefore = static_cast<double>(UNIT_HP_STEPS),
                .realAfter = static_cast<double>(HALF_STEPS), .targetCapital = STAKE_HIGH, .targetKnowledge = 0};
            eval.shots = reverseShots ? std::vector<ReplyPassShot>{sB, sA} : std::vector<ReplyPassShot>{sA, sB};
            return ev.testF1RetaliationResult(eval);
        }

        MilliFunds evalLawAFMultiTheaterDeterrence(
            std::uint64_t subSess, bool includeSouth, bool sharedRetHitsSouth)
        {
            static constexpr int W_AF = 10, H_AF = 6, RS_X = 2, RS_Y = 1, TN_X = 6, TN_Y = 1;
            static constexpr int EN_X = 8, EN1_Y = 0, EN2_Y = 2, TS_X = 5, TS_Y = 4, ES_X = 4, ES_Y = 4;
            static constexpr int MP_EN = 3, R_MIN_AF = 2, R_MAX_AF = 5;
            static constexpr qint32 ID_TN = 8071, ID_RS = 8072, ID_EN1 = 8073, ID_EN2 = 8074;
            static constexpr qint32 ID_TS = 8075, ID_ES = 8076;
            static constexpr MilliFunds COST_TN = 10'000'000, COST_EN = 20'000'000;
            static constexpr MilliFunds COST_TS = 6'000'000, COST_ES = 10'000'000;
            static constexpr double DMG_HALF = 50.0, DMG_KILL = 100.0, DMG_RS_EN = 60.0, DMG_RS_ES = 10.0;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_AF; loc->height = H_AF;
            loc->grids = {makeGrid(W_AF, H_AF, [](int, int) { return 1; })};

            std::vector<CombatPawn> pawns;
            std::vector<KnownUnit> knowns;
            std::vector<KnownUnitLink> links;
            std::vector<AssignmentActor> actors;
            std::vector<int> stockRows;
            int kiTn = NO_UNIT, kiRs = NO_UNIT, kiEn1 = NO_UNIT, kiEn2 = NO_UNIT, kiTs = NO_UNIT, kiEs = NO_UNIT;

            auto addFriendly = [&](qint32 id, TilePoint pos, int mp, MilliFunds cost, int minR, int maxR,
                                   bool armed, bool moveFire, int & outKi) -> std::size_t {
                outKi = static_cast<int>(pawns.size());
                auto p = makePawn(id, pos, mp, cost, false, false, 0, 0);
                p.hasNativeWeapon = armed;
                pawns.push_back(p);
                knowns.push_back(makeKnown(pos, 0, mp, minR, maxR, armed, moveFire, false));
                links.push_back({id, pos});
                const std::size_t aIdx = actors.size();
                actors.push_back({outKi, id, {makePosCand(outKi, pos, pos, cost)}});
                stockRows.push_back(NO_STOCK_ROW);
                return aIdx;
            };
            auto addEnemy = [&](qint32 id, TilePoint pos, int mp, MilliFunds cost, int & outKi) {
                outKi = static_cast<int>(pawns.size());
                pawns.push_back(makePawn(id, pos, mp, cost, true, false, 0, 0));
                knowns.push_back(makeKnown(pos, 1, mp, 1, 1, true, true, false));
                links.push_back({id, pos});
            };

            const std::size_t actorTn = addFriendly(ID_TN, {TN_X, TN_Y}, 0, COST_TN, 0, 0, false, false, kiTn);
            addFriendly(ID_RS, {RS_X, RS_Y}, 0, COST_HTANK, R_MIN_AF, R_MAX_AF, true, false, kiRs);
            addEnemy(ID_EN1, {EN_X, EN1_Y}, MP_EN, COST_EN, kiEn1);
            addEnemy(ID_EN2, {EN_X, EN2_Y}, MP_EN, COST_EN, kiEn2);
            {
                auto & cand = actors[actorTn].candidates[0];
                auto tf = std::make_shared<ReplyTileFacts>();
                tf->target = {TN_X, TN_Y};
                tf->shooters.push_back(ReplyShooterFacts{
                    .slot = 0, .shooterIndex = kiEn1, .tile = {EN_X, EN1_Y}, .dayStartHpSteps = UNIT_HP_STEPS,
                    .distance = 1, .live = true, .direct = true, .firingTiles = {{TN_X, EN1_Y}}, .cost = COST_EN});
                tf->shooters.push_back(ReplyShooterFacts{
                    .slot = 1, .shooterIndex = kiEn2, .tile = {EN_X, EN2_Y}, .dayStartHpSteps = UNIT_HP_STEPS,
                    .distance = 1, .live = true, .direct = true, .firingTiles = {{TN_X, EN2_Y}}, .cost = COST_EN});
                auto rf = std::make_shared<ReplyFacts>(*cand.replyFacts);
                rf->tile = std::move(tf);
                rf->shots = {ReplyShotBase{DMG_HALF, DMG_HALF, 0.0}, ReplyShotBase{DMG_HALF, DMG_HALF, 0.0}};
                cand.replyFacts = std::move(rf);
            }
            if (includeSouth)
            {
                const std::size_t actorTs = addFriendly(ID_TS, {TS_X, TS_Y}, 0, COST_TS, 0, 0, false, false, kiTs);
                addEnemy(ID_ES, {ES_X, ES_Y}, 1, COST_ES, kiEs);
                auto & cand = actors[actorTs].candidates[0];
                auto tf = std::make_shared<ReplyTileFacts>();
                tf->target = {TS_X, TS_Y};
                tf->shooters.push_back(ReplyShooterFacts{
                    .slot = 0, .shooterIndex = kiEs, .tile = {ES_X, ES_Y}, .dayStartHpSteps = UNIT_HP_STEPS,
                    .distance = 1, .live = true, .direct = true, .firingTiles = {{ES_X, ES_Y}}, .cost = COST_ES});
                auto rf = std::make_shared<ReplyFacts>(*cand.replyFacts);
                rf->tile = std::move(tf);
                rf->shots = {ReplyShotBase{DMG_KILL, DMG_KILL, 0.0}};
                cand.replyFacts = std::move(rf);
            }
            loc->units = pawns;
            loc->weapon = [kiTn, kiRs, kiEn1, kiEn2, kiTs, kiEs, sharedRetHitsSouth](int a, int d, int dist) {
                if ((a == kiEn1 || a == kiEn2) && d == kiTn && dist == 1)
                    return DMG_HALF;
                if (a == kiEs && d == kiTs && dist == 1)
                    return DMG_KILL;
                if (a == kiRs && (d == kiEn1 || d == kiEn2) && dist >= R_MIN_AF && dist <= R_MAX_AF)
                    return DMG_RS_EN;
                if (sharedRetHitsSouth && a == kiRs && d == kiEs && dist >= R_MIN_AF && dist <= R_MAX_AF)
                    return DMG_RS_ES;
                return 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W_AF, H_AF, knowns);
            const auto built = buildProb(subSess, links, actors, stockRows);
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AF, H_AF, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W_AF), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            const std::vector<int> zeros(actors.size(), 0);
            return ev.evaluate(zeros).worstEconomicValue;
        }

        MilliFunds evalLawAGCoverMonotonicity(std::uint64_t subSess, bool weakCover, bool enemyMirror)
        {
            static constexpr int W_AG = 13, H_AG = 3, TGT_X = 11, COV_X = 10, WALL_X = 12;
            static constexpr int MP_U1 = 3, MP_U2 = 2, MP_K = 4;
            static constexpr qint32 ID_T = 8081, ID_C = 8082, ID_U1 = 8083, ID_U2 = 8084, ID_K = 8085;
            static constexpr MilliFunds COST_T = 15'000'000, COST_U1 = 4'000'000, COST_K = 14'000'000;
            static constexpr double DMG_U = 50.0, DMG_K = 80.0, DMG_COV_STRONG = 90.0, DMG_COV_WEAK = 80.0, DMG_COV_U1 = 1.0;
            const double covOnK = weakCover ? DMG_COV_WEAK : DMG_COV_STRONG;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_AG; loc->height = H_AG;
            loc->grids = {makeGrid(W_AG, H_AG, [](int x, int y) {
                if (x == WALL_X)
                    return 0;
                if (x == TGT_X && y != 1)
                    return 0;
                return 1;
            })};
            const qint32 attOwner = enemyMirror ? 1 : 0;
            const qint32 defOwner = enemyMirror ? 0 : 1;
            auto pT = makePawn(ID_T, {TGT_X, 1}, 0, COST_T, !enemyMirror, false, 0, 0);
            auto pC = makePawn(ID_C, {COV_X, 0}, 0, COST_TANK, !enemyMirror, false, 0, 0);
            pT.hasNativeWeapon = false;
            auto pU1 = makePawn(ID_U1, {0, 0}, MP_U1, COST_U1, enemyMirror, false, 0, 0);
            auto pU2 = makePawn(ID_U2, {0, 2}, MP_U2, COST_U1, enemyMirror, false, 0, 0);
            auto pK = makePawn(ID_K, {0, 1}, MP_K, COST_K, enemyMirror, false, 0, 0);
            loc->units = {pT, pC, pU1, pU2, pK};
            loc->weapon = [covOnK](int a, int d, int dist) {
                if (dist != 1)
                    return 0.0;
                if ((a == 2 || a == IDX_3) && d == 0)
                    return DMG_U;
                if (a == IDX_4 && d == 0)
                    return DMG_K;
                if (a == 1 && d == IDX_4)
                    return covOnK;
                if (a == 1 && d == 2)
                    return DMG_COV_U1;
                return 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W_AG, H_AG, {
                makeKnown({TGT_X, 1}, defOwner, 0, 0, 0, false, false, false),
                makeKnown({COV_X, 0}, defOwner, 0, 1, 1, true, true, false),
                makeKnown({0, 0}, attOwner, MP_U1, 1, 1, true, true, false),
                makeKnown({0, 2}, attOwner, MP_U2, 1, 1, true, true, false),
                makeKnown({0, 1}, attOwner, MP_K, 1, 1, true, true, false)});
            const std::vector<KnownUnitLink> links{
                {ID_T, {TGT_X, 1}}, {ID_C, {COV_X, 0}}, {ID_U1, {0, 0}}, {ID_U2, {0, 2}}, {ID_K, {0, 1}}};
            const auto field = makeEmptyField(W_AG);
            if (!enemyMirror)
            {
                const auto built = buildProb(
                    subSess, links,
                    {{2, ID_U1, {makePosCand(2, {0, 0}, {0, 0}, COST_U1)}},
                     {IDX_3, ID_U2, {makePosCand(IDX_3, {0, 2}, {0, 2}, COST_U1)}},
                     {IDX_4, ID_K, {makePosCand(IDX_4, {0, 1}, {0, 1}, COST_K)}}},
                    {NO_STOCK_ROW, NO_STOCK_ROW, NO_STOCK_ROW});
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AG, H_AG, loc);
                UnifiedTeamEvaluator ev(*built.problem, k, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                return ev.evaluate(std::array<int, IDX_3>{0, 0, 0}).forwardCoverage;
            }
            const auto built = buildProb(
                subSess, links,
                {{0, ID_T, {makePosCand(0, {TGT_X, 1}, {TGT_X, 1}, COST_T)}}},
                {NO_STOCK_ROW});
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AG, H_AG, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            return ev.evaluate(std::array<int, 1>{0}).forwardCoverage;
        }

        MilliFunds evalLawAHE0FleeContinuity(std::uint64_t subSess, int heliX)
        {
            static constexpr int W_AH = 16, H_AH = 2, RKT_EN_X = 8, RKT_MIN_R = 3, RKT_MAX_R = 5;
            static constexpr int MP_RKT = 5, MP_H = 6;
            static constexpr qint32 ID_UR = 8091, ID_UH = 8092, ID_ER = 8093;
            static constexpr MilliFunds COST_RKT = 15'000'000, COST_H = 9'000'000;
            static constexpr double DMG_RKT = 100.0, DMG_H = 65.0;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_AH; loc->height = H_AH;
            loc->grids = {makeGrid(W_AH, H_AH, [](int, int) { return 1; })};
            auto pUr = makePawn(ID_UR, {0, 0}, MP_RKT, COST_RKT, false, false, 0, 0);
            auto pUh = makePawn(ID_UH, {heliX, 1}, MP_H, COST_H, false, true, 0, 0);
            auto pEr = makePawn(ID_ER, {RKT_EN_X, 0}, MP_RKT, COST_RKT, true, false, 0, 0);
            pEr.hasNativeWeapon = false;
            loc->units = {pUr, pUh, pEr};
            loc->weapon = [](int a, int d, int dist) {
                if (a == 0 && d == 2 && dist >= RKT_MIN_R && dist <= RKT_MAX_R)
                    return DMG_RKT;
                if (a == 1 && d == 2 && dist == 1)
                    return DMG_H;
                return 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W_AH, H_AH, {
                makeKnown({0, 0}, 0, MP_RKT, RKT_MIN_R, RKT_MAX_R, true, false, false),
                makeKnown({heliX, 1}, 0, MP_H, 1, 1, true, true, true),
                makeKnown({RKT_EN_X, 0}, 1, MP_RKT, 0, 0, false, false, false)});
            const auto built = buildProb(
                subSess,
                {{ID_UR, {0, 0}}, {ID_UH, {heliX, 1}}, {ID_ER, {RKT_EN_X, 0}}},
                {{0, ID_UR, {makePosCand(0, {0, 0}, {0, 0}, COST_RKT)}},
                 {1, ID_UH, {makePosCand(1, {heliX, 1}, {heliX, 1}, COST_H)}}},
                {NO_STOCK_ROW, NO_STOCK_ROW});
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AH, H_AH, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W_AH), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            return ev.evaluate(std::array<int, 2>{0, 0}).forwardCoverage;
        }

        MilliFunds evalLawAHE0FleeNoCoverTeleport(std::uint64_t subSess, int aaX)
        {
            static constexpr int W_AH = 18, H_AH = 3, RKT_EN_X = 8, EH_X = 9, RKT_MIN_R = 3, RKT_MAX_R = 5;
            static constexpr int MP_RKT = 5, MP_AA = 6, MP_EH = 3;
            static constexpr qint32 ID_UR = 8095, ID_UAA = 8096, ID_ER = 8097, ID_EH = 8098;
            static constexpr MilliFunds COST_RKT = 15'000'000, COST_AA = 8'000'000, COST_EH = 9'000'000;
            static constexpr double DMG_KILL = 100.0;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_AH; loc->height = H_AH;
            loc->grids = {makeGrid(W_AH, H_AH, [](int, int) { return 1; })};
            auto pUr = makePawn(ID_UR, {0, 2}, MP_RKT, COST_RKT, false, false, 0, 0);
            auto pUaa = makePawn(ID_UAA, {aaX, 0}, MP_AA, COST_AA, false, false, 0, 0);
            auto pEr = makePawn(ID_ER, {RKT_EN_X, 2}, 0, COST_RKT, true, false, 0, 0);
            pEr.hasNativeWeapon = false;
            auto pEh = makePawn(ID_EH, {EH_X, 0}, MP_EH, COST_EH, true, true, 0, 0);
            loc->units = {pUr, pUaa, pEr, pEh};
            loc->weapon = [](int a, int d, int dist) {
                if (a == 0 && d == 2 && dist >= RKT_MIN_R && dist <= RKT_MAX_R)
                    return DMG_KILL;
                if (a == 1 && d == IDX_3 && dist == 1)
                    return DMG_KILL;
                if (a == IDX_3 && d == 0 && dist == 1)
                    return DMG_KILL;
                return 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W_AH, H_AH, {
                makeKnown({0, 2}, 0, MP_RKT, RKT_MIN_R, RKT_MAX_R, true, false, false),
                makeKnown({aaX, 0}, 0, MP_AA, 1, 1, true, true, false),
                makeKnown({RKT_EN_X, 2}, 1, 0, 0, 0, false, false, false),
                makeKnown({EH_X, 0}, 1, MP_EH, 1, 1, true, true, true)});
            const auto built = buildProb(
                subSess,
                {{ID_UR, {0, 2}}, {ID_UAA, {aaX, 0}}, {ID_ER, {RKT_EN_X, 2}}, {ID_EH, {EH_X, 0}}},
                {{0, ID_UR, {makePosCand(0, {0, 2}, {0, 2}, COST_RKT)}},
                 {1, ID_UAA, {makePosCand(1, {aaX, 0}, {aaX, 0}, COST_AA)}}},
                {NO_STOCK_ROW, NO_STOCK_ROW});
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AH, H_AH, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, makeEmptyField(W_AH), {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            return ev.evaluate(std::array<int, 2>{0, 0}).forwardCoverage;
        }

        MilliFunds evalLawAIIndirectRingOccFallback(
            std::uint64_t subSess, int coverX, bool separateBlockerOnRing, bool withCoverDmg, bool enemyMirror)
        {
            static constexpr int W_AI = 10, H_AI = 1, RING_X = 3, ARTY_X = 8, MP_ARTY_AI = 5;
            static constexpr qint32 ID_TGT = 8101, ID_COV = 8102, ID_ARTY = 8103, ID_BLK = 8104;
            static constexpr MilliFunds COST_TGT_AI = 10'000'000, COST_ARTY_AI = 16'000'000;
            static constexpr double DMG_ARTY_AI = 80.0, DMG_COV_AI = 120.0;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_AI; loc->height = H_AI;
            loc->grids = {
                makeGrid(W_AI, H_AI, [](int, int) { return 1; }),
                makeGrid(W_AI, H_AI, [](int x, int) { return x <= RING_X ? 1 : -1; })};
            const qint32 defOwner = enemyMirror ? 1 : 0;
            const qint32 attOwner = enemyMirror ? 0 : 1;
            auto pTgt = makePawn(ID_TGT, {0, 0}, 0, COST_TGT_AI, enemyMirror, false, 0, 0);
            pTgt.hasNativeWeapon = false;
            auto pCov = makePawn(ID_COV, {coverX, 0}, 2, COST_TANK, enemyMirror, false, 1, 1);
            auto pArty = makePawn(ID_ARTY, {ARTY_X, 0}, MP_ARTY_AI, COST_ARTY_AI, !enemyMirror, false, 0, 0);
            std::vector<CombatPawn> pawns{pTgt, pCov, pArty};
            std::vector<KnownUnit> knowns{
                makeKnown({0, 0}, defOwner, 0, 0, 0, false, false, false),
                makeKnown({coverX, 0}, defOwner, 2, 1, 1, true, true, false),
                makeKnown({ARTY_X, 0}, attOwner, MP_ARTY_AI, ARTY_MIN_R, ARTY_MAX_R, true, false, false)};
            std::vector<KnownUnitLink> links{
                {ID_TGT, {0, 0}}, {ID_COV, {coverX, 0}}, {ID_ARTY, {ARTY_X, 0}}};
            if (separateBlockerOnRing)
            {
                auto pBlk = makePawn(ID_BLK, {RING_X, 0}, 0, COST_INF, enemyMirror, false, 0, 0);
                pBlk.hasNativeWeapon = false;
                pawns.push_back(pBlk);
                knowns.push_back(makeKnown({RING_X, 0}, defOwner, 0, 0, 0, false, false, false));
                links.push_back({ID_BLK, {RING_X, 0}});
            }
            loc->units = std::move(pawns);
            loc->weapon = [withCoverDmg](int a, int d, int dist) {
                if (a == 2 && d == 0 && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R)
                    return DMG_ARTY_AI;
                if (withCoverDmg && a == 1 && d == 2 && dist == 1)
                    return DMG_COV_AI;
                return 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W_AI, H_AI, knowns);
            const auto field = makeEmptyField(W_AI);
            if (!enemyMirror)
            {
                std::vector<AssignmentActor> actors{
                    {0, ID_TGT, {makePosCand(0, {0, 0}, {0, 0}, COST_TGT_AI)}},
                    {1, ID_COV, {makePosCand(1, {coverX, 0}, {coverX, 0}, COST_TANK)}}};
                std::vector<int> rows{NO_STOCK_ROW, NO_STOCK_ROW};
                if (separateBlockerOnRing)
                {
                    actors.push_back({IDX_3, ID_BLK, {makePosCand(IDX_3, {RING_X, 0}, {RING_X, 0}, COST_INF)}});
                    rows.push_back(NO_STOCK_ROW);
                }
                const auto built = buildProb(subSess, links, actors, rows);
                std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AI, H_AI, loc);
                UnifiedTeamEvaluator ev(*built.problem, k, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
                const std::vector<int> zeros(actors.size(), 0);
                return ev.evaluate(zeros).forwardCoverage;
            }
            const auto built = buildProb(
                subSess, links,
                {{2, ID_ARTY, {makePosCand(2, {ARTY_X, 0}, {ARTY_X, 0}, COST_ARTY_AI)}}},
                {NO_STOCK_ROW});
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AI, H_AI, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            return ev.evaluate(std::array<int, 1>{0}).forwardCoverage;
        }

        MilliFunds evalLawAJF1BaitAndMulti(
            std::uint64_t subSess, int coverX, bool withCleanAttacker, MilliFunds baitCost, bool enemyMirror)
        {
            static constexpr int W_AJ = 14, H_AJ = 2, BAIT_X = 6, EN_X = 11, GUARD_X = 12, CLEAN_TGT_X = 10, CLEAN_ATT_X = 12;
            static constexpr int MP_EQ_AJ = 4, IDX_GUARD_AJ = 3, IDX_CT_AJ = 4, IDX_CA_AJ = 5;
            static constexpr qint32 ID_BAIT = 8121, ID_COV = 8122, ID_EN = 8123, ID_GUARD = 8126, ID_CT = 8124, ID_CA = 8125;
            static constexpr MilliFunds COST_COV_AJ = 20'000'000, COST_EN_AJ = 16'000'000, COST_GUARD_AJ = 30'000'000;
            static constexpr MilliFunds COST_CT_AJ = 5'000'000, COST_CA_AJ = 6'000'000;
            static constexpr double DMG_KILL_AJ = 100.0, DMG_COV_AJ = 120.0;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_AJ; loc->height = H_AJ;
            loc->grids = {makeGrid(W_AJ, H_AJ, [](int, int) { return 1; })};
            const qint32 defOwner = enemyMirror ? 1 : 0;
            const qint32 attOwner = enemyMirror ? 0 : 1;
            auto pBait = makePawn(ID_BAIT, {BAIT_X, 0}, 0, baitCost, enemyMirror, false, 0, 0);
            pBait.hasNativeWeapon = false;
            auto pCov = makePawn(ID_COV, {coverX, 0}, MP_EQ_AJ, COST_COV_AJ, enemyMirror, false, 0, 0);
            auto pEn = makePawn(ID_EN, {EN_X, 0}, MP_EQ_AJ, COST_EN_AJ, !enemyMirror, false, 0, 0);
            auto pGuard = makePawn(ID_GUARD, {GUARD_X, 0}, 0, COST_GUARD_AJ, !enemyMirror, false, 0, 0);
            std::vector<CombatPawn> pawns{pBait, pCov, pEn, pGuard};
            std::vector<KnownUnit> knowns{
                makeKnown({BAIT_X, 0}, defOwner, 0, 0, 0, false, false, false),
                makeKnown({coverX, 0}, defOwner, MP_EQ_AJ, 1, 1, true, true, false),
                makeKnown({EN_X, 0}, attOwner, MP_EQ_AJ, 1, 1, true, true, false),
                makeKnown({GUARD_X, 0}, attOwner, 0, 1, 2, true, false, false)};
            std::vector<KnownUnitLink> links{
                {ID_BAIT, {BAIT_X, 0}}, {ID_COV, {coverX, 0}}, {ID_EN, {EN_X, 0}}, {ID_GUARD, {GUARD_X, 0}}};
            if (withCleanAttacker)
            {
                auto pCt = makePawn(ID_CT, {CLEAN_TGT_X, 1}, 0, COST_CT_AJ, enemyMirror, false, 0, 0);
                pCt.hasNativeWeapon = false;
                auto pCa = makePawn(ID_CA, {CLEAN_ATT_X, 1}, 2, COST_CA_AJ, !enemyMirror, false, 0, 0);
                pawns.push_back(pCt);
                pawns.push_back(pCa);
                knowns.push_back(makeKnown({CLEAN_TGT_X, 1}, defOwner, 0, 0, 0, false, false, false));
                knowns.push_back(makeKnown({CLEAN_ATT_X, 1}, attOwner, 2, 1, 1, true, true, false));
                links.push_back({ID_CT, {CLEAN_TGT_X, 1}});
                links.push_back({ID_CA, {CLEAN_ATT_X, 1}});
            }
            loc->units = std::move(pawns);
            loc->weapon = [withCleanAttacker](int a, int d, int dist) {
                if (a == IDX_GUARD_AJ && d == 1 && dist >= 1 && dist <= 2)
                    return DMG_COV_AJ;
                if (dist != 1)
                    return 0.0;
                if (a == 2 && d == 0)
                    return DMG_KILL_AJ;
                if (a == 1 && d == 2)
                    return DMG_COV_AJ;
                if (withCleanAttacker && a == IDX_CA_AJ && d == IDX_CT_AJ)
                    return DMG_KILL_AJ;
                return 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W_AJ, H_AJ, knowns);
            const auto field = makeEmptyField(W_AJ);
            std::vector<AssignmentActor> actors;
            std::vector<int> rows;
            if (!enemyMirror)
            {
                actors.push_back({0, ID_BAIT, {makePosCand(0, {BAIT_X, 0}, {BAIT_X, 0}, baitCost)}});
                actors.push_back({1, ID_COV, {makePosCand(1, {coverX, 0}, {coverX, 0}, COST_COV_AJ)}});
                rows.assign(2, NO_STOCK_ROW);
                if (withCleanAttacker)
                {
                    actors.push_back({IDX_CT_AJ, ID_CT, {makePosCand(IDX_CT_AJ, {CLEAN_TGT_X, 1}, {CLEAN_TGT_X, 1}, COST_CT_AJ)}});
                    rows.push_back(NO_STOCK_ROW);
                }
            }
            else
            {
                actors.push_back({2, ID_EN, {makePosCand(2, {EN_X, 0}, {EN_X, 0}, COST_EN_AJ)}});
                actors.push_back({IDX_GUARD_AJ, ID_GUARD, {makePosCand(IDX_GUARD_AJ, {GUARD_X, 0}, {GUARD_X, 0}, COST_GUARD_AJ)}});
                rows.assign(2, NO_STOCK_ROW);
                if (withCleanAttacker)
                {
                    actors.push_back({IDX_CA_AJ, ID_CA, {makePosCand(IDX_CA_AJ, {CLEAN_ATT_X, 1}, {CLEAN_ATT_X, 1}, COST_CA_AJ)}});
                    rows.push_back(NO_STOCK_ROW);
                }
            }
            const auto built = buildProb(subSess, links, actors, rows);
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AJ, H_AJ, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            const std::vector<int> zeros(actors.size(), 0);
            return ev.evaluate(zeros).forwardCoverage;
        }

        MilliFunds evalLawAKPass2MeleeSlots(
            std::uint64_t subSess, bool withBlocker, bool turn1Simultaneous, bool enemyMirror)
        {
            static constexpr int W_AK = 10, H_AK = 2, MP_FAST_AK = 4, MP_SLOW_AK = 2;
            static constexpr int P2_A1_X = 6, P2_A2_X = 9, T1_A_X = 2;
            static constexpr qint32 ID_TGT = 8141, ID_A1 = 8142, ID_A2 = 8143, ID_BLK = 8144;
            static constexpr MilliFunds COST_TGT_AK = 15'000'000, COST_A1_AK = 4'000'000, COST_A2_AK = 3'000'000;
            static constexpr MilliFunds COST_BLK_AK = 5'000'000;
            static constexpr double DMG_AK = 40.0;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_AK; loc->height = H_AK;
            loc->grids = {makeGrid(W_AK, H_AK, [](int, int) { return 1; })};
            const qint32 defOwner = enemyMirror ? 1 : 0;
            const qint32 attOwner = enemyMirror ? 0 : 1;
            const TilePoint a1Pos = turn1Simultaneous ? TilePoint{T1_A_X, 0} : TilePoint{P2_A1_X, 0};
            const TilePoint a2Pos = turn1Simultaneous ? TilePoint{T1_A_X, 1} : TilePoint{P2_A2_X, 0};
            const int a2Move = turn1Simultaneous ? MP_FAST_AK : MP_SLOW_AK;
            auto pTgt = makePawn(ID_TGT, {0, 0}, 0, COST_TGT_AK, enemyMirror, false, 0, 0);
            pTgt.hasNativeWeapon = false;
            auto pA1 = makePawn(ID_A1, a1Pos, MP_FAST_AK, COST_A1_AK, !enemyMirror, false, 0, 0);
            auto pA2 = makePawn(ID_A2, a2Pos, a2Move, COST_A2_AK, !enemyMirror, false, 0, 0);
            std::vector<CombatPawn> pawns{pTgt, pA1, pA2};
            std::vector<KnownUnit> knowns{
                makeKnown({0, 0}, defOwner, 0, 0, 0, false, false, false),
                makeKnown(a1Pos, attOwner, MP_FAST_AK, 1, 1, true, true, false),
                makeKnown(a2Pos, attOwner, a2Move, 1, 1, true, true, false)};
            std::vector<KnownUnitLink> links{
                {ID_TGT, {0, 0}}, {ID_A1, a1Pos}, {ID_A2, a2Pos}};
            if (withBlocker)
            {
                auto pBlk = makePawn(ID_BLK, {0, 1}, 0, COST_BLK_AK, enemyMirror, false, 0, 0);
                pBlk.hasNativeWeapon = false;
                pawns.push_back(pBlk);
                knowns.push_back(makeKnown({0, 1}, defOwner, 0, 0, 0, false, false, false));
                links.push_back({ID_BLK, {0, 1}});
            }
            loc->units = std::move(pawns);
            loc->weapon = [](int a, int d, int dist) {
                return (dist == 1 && (a == 1 || a == 2) && d == 0) ? DMG_AK : 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W_AK, H_AK, knowns);
            const auto field = makeEmptyField(W_AK);
            std::vector<AssignmentActor> actors;
            std::vector<int> rows;
            if (!enemyMirror)
            {
                actors.push_back({0, ID_TGT, {makePosCand(0, {0, 0}, {0, 0}, COST_TGT_AK)}});
                rows.push_back(NO_STOCK_ROW);
                if (withBlocker)
                {
                    actors.push_back({IDX_3, ID_BLK, {makePosCand(IDX_3, {0, 1}, {0, 1}, COST_BLK_AK)}});
                    rows.push_back(NO_STOCK_ROW);
                }
            }
            else
            {
                actors.push_back({1, ID_A1, {makePosCand(1, a1Pos, a1Pos, COST_A1_AK)}});
                actors.push_back({2, ID_A2, {makePosCand(2, a2Pos, a2Pos, COST_A2_AK)}});
                rows.assign(2, NO_STOCK_ROW);
            }
            const auto built = buildProb(subSess, links, actors, rows);
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AK, H_AK, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            const std::vector<int> zeros(actors.size(), 0);
            return ev.evaluate(zeros).forwardCoverage;
        }

        MilliFunds evalLawALMinBreachTurnsF1Gate(
            std::uint64_t subSess, bool sealedBox, bool turn1Threat, bool enemyMirror)
        {
            static constexpr int W_AL = 10, H_AL = 2, MP_ATT_AL = 4, P2_ATT_X_AL = 6, T1_ATT_X_AL = 2;
            static constexpr qint32 ID_TGT = 8161, ID_ATT = 8162, ID_BLK1 = 8163, ID_BLK2 = 8164;
            static constexpr MilliFunds COST_TGT_AL = 15'000'000, COST_ATT_AL = 5'000'000, COST_BLK_AL = 5'000'000;
            static constexpr double DMG_KILL_AL = 100.0;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_AL; loc->height = H_AL;
            loc->grids = {makeGrid(W_AL, H_AL, [](int, int) { return 1; })};
            const qint32 defOwner = enemyMirror ? 1 : 0;
            const qint32 attOwner = enemyMirror ? 0 : 1;
            const TilePoint attPos = turn1Threat ? TilePoint{T1_ATT_X_AL, 0} : TilePoint{P2_ATT_X_AL, 0};
            auto pTgt = makePawn(ID_TGT, {0, 0}, 0, COST_TGT_AL, enemyMirror, false, 0, 0);
            pTgt.hasNativeWeapon = false;
            auto pAtt = makePawn(ID_ATT, attPos, MP_ATT_AL, COST_ATT_AL, !enemyMirror, false, 0, 0);
            std::vector<CombatPawn> pawns{pTgt, pAtt};
            std::vector<KnownUnit> knowns{
                makeKnown({0, 0}, defOwner, 0, 0, 0, false, false, false),
                makeKnown(attPos, attOwner, MP_ATT_AL, 1, 1, true, true, false)};
            std::vector<KnownUnitLink> links{{ID_TGT, {0, 0}}, {ID_ATT, attPos}};
            if (sealedBox)
            {
                auto pBlk1 = makePawn(ID_BLK1, {1, 0}, 0, COST_BLK_AL, enemyMirror, false, 0, 0);
                pBlk1.hasNativeWeapon = false;
                auto pBlk2 = makePawn(ID_BLK2, {0, 1}, 0, COST_BLK_AL, enemyMirror, false, 0, 0);
                pBlk2.hasNativeWeapon = false;
                pawns.push_back(pBlk1);
                pawns.push_back(pBlk2);
                knowns.push_back(makeKnown({1, 0}, defOwner, 0, 0, 0, false, false, false));
                knowns.push_back(makeKnown({0, 1}, defOwner, 0, 0, 0, false, false, false));
                links.push_back({ID_BLK1, {1, 0}});
                links.push_back({ID_BLK2, {0, 1}});
            }
            loc->units = std::move(pawns);
            loc->weapon = [](int a, int d, int dist) {
                return (dist == 1 && a == 1 && d == 0) ? DMG_KILL_AL : 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W_AL, H_AL, knowns);
            const auto field = makeEmptyField(W_AL);
            std::vector<AssignmentActor> actors;
            std::vector<int> rows;
            if (!enemyMirror)
            {
                actors.push_back({0, ID_TGT, {makePosCand(0, {0, 0}, {0, 0}, COST_TGT_AL)}});
                rows.push_back(NO_STOCK_ROW);
                if (sealedBox)
                {
                    actors.push_back({2, ID_BLK1, {makePosCand(2, {1, 0}, {1, 0}, COST_BLK_AL)}});
                    actors.push_back({IDX_3, ID_BLK2, {makePosCand(IDX_3, {0, 1}, {0, 1}, COST_BLK_AL)}});
                    rows.push_back(NO_STOCK_ROW);
                    rows.push_back(NO_STOCK_ROW);
                }
            }
            else
            {
                actors.push_back({1, ID_ATT, {makePosCand(1, attPos, attPos, COST_ATT_AL)}});
                rows.push_back(NO_STOCK_ROW);
            }
            const auto built = buildProb(subSess, links, actors, rows);
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AL, H_AL, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            const std::vector<int> zeros(actors.size(), 0);
            return ev.evaluate(zeros).forwardCoverage;
        }

        enum class LawANMode
        {
            TiresOnRoadVsFoot,
            TiresOnPlainsVsFoot,
            MechOnMountainVsRecon,
            FasterReconVsRocket
        };

        MilliFunds evalLawANTerrainSpeedEvasion(
            std::uint64_t subSess, LawANMode mode, bool enemyMirror)
        {
            static constexpr int W_ROAD = 20, W_MTN = 14, W_FAST = 24;
            static constexpr int TGT_X_FOOT = 6, TGT_X_MTN = 10, TGT_X_FAST = 10;
            static constexpr int MP_FOOT = 3, MP_TIRES = 5, MP_MECH = 2, MP_RECON = 8;
            static constexpr int RKT_MIN_R = 3, RKT_MAX_R = 5;
            static constexpr qint32 ID_ATT = 8181, ID_TGT = 8182;
            static constexpr MilliFunds COST_ATT_AN = 4'000'000, COST_TGT_AN = 15'000'000;
            static constexpr double DMG_AN = 50.0;
            int mapW = W_ROAD;
            int tgtX = TGT_X_FOOT;
            if (mode == LawANMode::MechOnMountainVsRecon)
            {
                mapW = W_MTN;
                tgtX = TGT_X_MTN;
            }
            else if (mode == LawANMode::FasterReconVsRocket)
            {
                mapW = W_FAST;
                tgtX = TGT_X_FAST;
            }
            const int attMp = (mode == LawANMode::MechOnMountainVsRecon || mode == LawANMode::FasterReconVsRocket)
                ? MP_RECON : MP_FOOT;
            const int tgtMp = mode == LawANMode::MechOnMountainVsRecon ? MP_MECH : MP_TIRES;
            const bool tgtIndirect = mode != LawANMode::MechOnMountainVsRecon;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = mapW; loc->height = 1;
            if (mode == LawANMode::TiresOnRoadVsFoot || mode == LawANMode::FasterReconVsRocket)
            {
                loc->grids = {makeGrid(mapW, 1, [](int, int) { return 1; }),
                              makeGrid(mapW, 1, [](int, int) { return 1; })};
            }
            else if (mode == LawANMode::TiresOnPlainsVsFoot)
            {
                loc->grids = {makeGrid(mapW, 1, [](int, int) { return 1; }),
                              makeGrid(mapW, 1, [](int, int) { return 2; })};
            }
            else
            {
                loc->grids = {makeGrid(mapW, 1, [&](int x, int) { return x <= TGT_X_MTN ? 1 : -1; }),
                              makeGrid(mapW, 1, [](int, int) { return 1; })};
            }
            const qint32 attOwner = enemyMirror ? 1 : 0;
            const qint32 tgtOwner = enemyMirror ? 0 : 1;
            auto pAtt = makePawn(ID_ATT, {0, 0}, attMp, COST_ATT_AN, enemyMirror, false, 0, 0);
            auto pTgt = makePawn(ID_TGT, {tgtX, 0}, tgtMp, COST_TGT_AN, !enemyMirror, false, 1, 1);
            loc->units = {pAtt, pTgt};
            loc->weapon = [](int a, int d, int dist) {
                return (dist == 1 && a == 0 && d == 1) ? DMG_AN : 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(mapW, 1, {
                makeKnown({0, 0}, attOwner, attMp, 1, 1, true, true, false),
                makeKnown({tgtX, 0}, tgtOwner, tgtMp, tgtIndirect ? RKT_MIN_R : 1,
                          tgtIndirect ? RKT_MAX_R : 1, true, !tgtIndirect, false)});
            const auto field = makeEmptyField(mapW);
            const std::vector<KnownUnitLink> links{{ID_ATT, {0, 0}}, {ID_TGT, {tgtX, 0}}};
            std::vector<AssignmentActor> actors;
            if (!enemyMirror)
                actors.push_back({0, ID_ATT, {makePosCand(0, {0, 0}, {0, 0}, COST_ATT_AN)}});
            else
                actors.push_back({1, ID_TGT, {makePosCand(1, {tgtX, 0}, {tgtX, 0}, COST_TGT_AN)}});
            const auto built = buildProb(subSess, links, actors, {NO_STOCK_ROW});
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(mapW, 1, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            return ev.evaluate(std::array<int, 1>{0}).forwardCoverage;
        }

        MilliFunds evalLawAMAlternatingSeeChain(
            std::uint64_t subSess, int plyDepth, bool enemyMirror)
        {
            static constexpr int W_AM = 30, H_AM = 2;
            static constexpr int ATT_X = 7, TGT_X = 16, C1_X = 21, A2_X = 7, C3_X = 23, A4_X = 8;
            static constexpr int MP_ATT = 7, MP_C1 = 6, MP_A2 = 5, MP_C3 = 4, MP_A4 = 3;
            static constexpr int IDX_C1 = 2, IDX_A2 = 3, IDX_C3 = 4, IDX_A4 = 5;
            static constexpr qint32 ID_ATT = 8201, ID_TGT = 8202, ID_C1 = 8203, ID_A2 = 8204, ID_C3 = 8205, ID_A4 = 8206;
            static constexpr MilliFunds COST_ATT = 15'000'000, COST_TGT = 10'000'000, COST_C1 = 20'000'000;
            static constexpr MilliFunds COST_A2 = 15'000'000, COST_C3 = 30'000'000, COST_A4 = 30'000'000;
            static constexpr double DMG_KILL_AM = 100.0;
            static constexpr int PLY_2 = 2, PLY_3 = 3, PLY_4 = 4;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_AM; loc->height = H_AM;
            loc->grids = {makeGrid(W_AM, H_AM, [](int, int) { return 1; })};
            const qint32 attOwner = enemyMirror ? 1 : 0;
            const qint32 defOwner = enemyMirror ? 0 : 1;
            auto pAtt = makePawn(ID_ATT, {ATT_X, 0}, MP_ATT, COST_ATT, enemyMirror, false, 0, 0);
            auto pTgt = makePawn(ID_TGT, {TGT_X, 0}, 0, COST_TGT, !enemyMirror, false, 0, 0);
            pTgt.hasNativeWeapon = false;
            auto pC1 = makePawn(ID_C1, {C1_X, 0}, MP_C1, COST_C1, !enemyMirror, false, 0, 0);
            std::vector<CombatPawn> pawns{pAtt, pTgt, pC1};
            std::vector<KnownUnit> knowns{
                makeKnown({ATT_X, 0}, attOwner, MP_ATT, 1, 1, true, true, false),
                makeKnown({TGT_X, 0}, defOwner, 0, 0, 0, false, false, false),
                makeKnown({C1_X, 0}, defOwner, MP_C1, 1, 1, true, true, false)};
            std::vector<KnownUnitLink> links{
                {ID_ATT, {ATT_X, 0}}, {ID_TGT, {TGT_X, 0}}, {ID_C1, {C1_X, 0}}};
            if (plyDepth >= PLY_2)
            {
                pawns.push_back(makePawn(ID_A2, {A2_X, 1}, MP_A2, COST_A2, enemyMirror, false, 0, 0));
                knowns.push_back(makeKnown({A2_X, 1}, attOwner, MP_A2, 1, 1, true, true, false));
                links.push_back({ID_A2, {A2_X, 1}});
            }
            if (plyDepth >= PLY_3)
            {
                pawns.push_back(makePawn(ID_C3, {C3_X, 1}, MP_C3, COST_C3, !enemyMirror, false, 0, 0));
                knowns.push_back(makeKnown({C3_X, 1}, defOwner, MP_C3, 1, 1, true, true, false));
                links.push_back({ID_C3, {C3_X, 1}});
            }
            if (plyDepth >= PLY_4)
            {
                pawns.push_back(makePawn(ID_A4, {A4_X, 1}, MP_A4, COST_A4, enemyMirror, false, 0, 0));
                knowns.push_back(makeKnown({A4_X, 1}, attOwner, MP_A4, 1, 1, true, true, false));
                links.push_back({ID_A4, {A4_X, 1}});
            }
            loc->units = std::move(pawns);
            loc->weapon = [plyDepth](int a, int d, int dist) {
                if (dist != 1)
                    return 0.0;
                if (a == 0 && d == 1)
                    return DMG_KILL_AM;
                if (a == IDX_C1 && d == 0)
                    return DMG_KILL_AM;
                if (plyDepth >= PLY_2 && a == IDX_A2 && d == IDX_C1)
                    return DMG_KILL_AM;
                if (plyDepth >= PLY_3 && a == IDX_C3 && d == IDX_A2)
                    return DMG_KILL_AM;
                if (plyDepth >= PLY_4 && a == IDX_A4 && d == IDX_C3)
                    return DMG_KILL_AM;
                return 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W_AM, H_AM, knowns);
            const auto field = makeEmptyField(W_AM);
            std::vector<AssignmentActor> actors;
            std::vector<int> rows;
            if (!enemyMirror)
            {
                actors.push_back({0, ID_ATT, {makePosCand(0, {ATT_X, 0}, {ATT_X, 0}, COST_ATT)}});
                rows.push_back(NO_STOCK_ROW);
                if (plyDepth >= PLY_2)
                {
                    actors.push_back({IDX_A2, ID_A2, {makePosCand(IDX_A2, {A2_X, 1}, {A2_X, 1}, COST_A2)}});
                    rows.push_back(NO_STOCK_ROW);
                }
                if (plyDepth >= PLY_4)
                {
                    actors.push_back({IDX_A4, ID_A4, {makePosCand(IDX_A4, {A4_X, 1}, {A4_X, 1}, COST_A4)}});
                    rows.push_back(NO_STOCK_ROW);
                }
            }
            else
            {
                actors.push_back({1, ID_TGT, {makePosCand(1, {TGT_X, 0}, {TGT_X, 0}, COST_TGT)}});
                actors.push_back({IDX_C1, ID_C1, {makePosCand(IDX_C1, {C1_X, 0}, {C1_X, 0}, COST_C1)}});
                rows.assign(2, NO_STOCK_ROW);
                if (plyDepth >= PLY_3)
                {
                    actors.push_back({IDX_C3, ID_C3, {makePosCand(IDX_C3, {C3_X, 1}, {C3_X, 1}, COST_C3)}});
                    rows.push_back(NO_STOCK_ROW);
                }
            }
            const auto built = buildProb(subSess, links, actors, rows);
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AM, H_AM, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            const std::vector<int> zeros(actors.size(), 0);
            return ev.evaluate(zeros).forwardCoverage;
        }

        UnifiedTeamScore evalLawAODirectSyncWaitTurn(
            std::uint64_t subSess, bool advanceForward, bool enemyMirror)
        {
            static constexpr int W_AO = 40, H_AO = 2;
            static constexpr int ATT_FWD_X = 12, ATT_BACK_X = 6, WING_X = 6, COV_X = 21, TGT_X = 23;
            static constexpr int MP_ATT_AO = 6, MP_WING_AO = 4, MP_COV_AO = 6;
            static constexpr int IDX_COV = 2, IDX_WING = 3;
            static constexpr qint32 ID_ATT = 8221, ID_TGT = 8222, ID_COV = 8223, ID_WING = 8224;
            static constexpr MilliFunds COST_ATT_AO = 9'000'000, COST_TGT_AO = 10'000'000;
            static constexpr MilliFunds COST_COV_AO = 12'000'000, COST_WING_AO = 7'000'000;
            static constexpr double DMG_KILL_AO = 100.0;
            const int attX = advanceForward ? ATT_FWD_X : ATT_BACK_X;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_AO; loc->height = H_AO;
            loc->grids = {makeGrid(W_AO, H_AO, [](int, int) { return 1; })};
            const qint32 attOwner = enemyMirror ? 1 : 0;
            const qint32 defOwner = enemyMirror ? 0 : 1;
            auto pAtt = makePawn(ID_ATT, {attX, 0}, MP_ATT_AO, COST_ATT_AO, enemyMirror, false, 0, 0);
            auto pTgt = makePawn(ID_TGT, {TGT_X, 0}, 0, COST_TGT_AO, !enemyMirror, false, 0, 0);
            pTgt.hasNativeWeapon = false;
            auto pCov = makePawn(ID_COV, {COV_X, 0}, MP_COV_AO, COST_COV_AO, !enemyMirror, false, 0, 0);
            auto pWing = makePawn(ID_WING, {WING_X, 1}, MP_WING_AO, COST_WING_AO, enemyMirror, false, 0, 0);
            loc->units = {pAtt, pTgt, pCov, pWing};
            loc->weapon = [](int a, int d, int dist) {
                if (dist != 1)
                    return 0.0;
                if (a == 0 && d == 1)
                    return DMG_KILL_AO;
                if (a == IDX_COV && d == 0)
                    return DMG_KILL_AO;
                if (a == IDX_WING && d == IDX_COV)
                    return DMG_KILL_AO;
                return 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W_AO, H_AO, {
                makeKnown({attX, 0}, attOwner, MP_ATT_AO, 1, 1, true, true, false),
                makeKnown({TGT_X, 0}, defOwner, 0, 0, 0, false, false, false),
                makeKnown({COV_X, 0}, defOwner, MP_COV_AO, 1, 1, true, true, false),
                makeKnown({WING_X, 1}, attOwner, MP_WING_AO, 1, 1, true, true, false)});
            const auto field = makeEmptyField(W_AO);
            const std::vector<KnownUnitLink> links{
                {ID_ATT, {attX, 0}}, {ID_TGT, {TGT_X, 0}}, {ID_COV, {COV_X, 0}}, {ID_WING, {WING_X, 1}}};
            std::vector<AssignmentActor> actors;
            std::vector<int> rows;
            if (!enemyMirror)
            {
                actors.push_back({0, ID_ATT, {makePosCand(0, {attX, 0}, {attX, 0}, COST_ATT_AO)}});
                actors.push_back({IDX_WING, ID_WING, {makePosCand(IDX_WING, {WING_X, 1}, {WING_X, 1}, COST_WING_AO)}});
                rows.assign(actors.size(), NO_STOCK_ROW);
            }
            else
            {
                actors.push_back({1, ID_TGT, {makePosCand(1, {TGT_X, 0}, {TGT_X, 0}, COST_TGT_AO)}});
                actors.push_back({IDX_COV, ID_COV, {makePosCand(IDX_COV, {COV_X, 0}, {COV_X, 0}, COST_COV_AO)}});
                rows.assign(actors.size(), NO_STOCK_ROW);
            }
            const auto built = buildProb(subSess, links, actors, rows);
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AO, H_AO, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            const std::vector<int> zeros(actors.size(), 0);
            return ev.evaluate(zeros);
        }

        enum class LawAPMode
        {
            SafeIndirectOnly,
            SafeIndirectPlusSuicidalDirect,
            ResilientDirectPlusSuicidalDirect
        };

        MilliFunds evalLawAPSeeSafeResponderAndFallback(
            std::uint64_t subSess, LawAPMode mode, bool enemyMirror)
        {
            static constexpr int W_AP = 40, H_AP = 2;
            static constexpr int ATT_X = 7, TGT_X = 16, C1_X = 21, C3_X = 20, IND_X = 10, FLAK_X = 6, TANK_X = 6;
            static constexpr int MP_ATT_AP = 7, MP_C1_AP = 6, MP_C3_AP = 3, MP_ALLY_AP = 5;
            static constexpr int IND_MIN_R = 3, IND_MAX_R = 5;
            static constexpr int IDX_C1 = 2, IDX_C3 = 3, IDX_ALLY1 = 4, IDX_FLAK = 5;
            static constexpr qint32 ID_ATT = 8241, ID_TGT = 8242, ID_C1 = 8243, ID_C3 = 8244, ID_ALLY1 = 8245, ID_FLAK = 8246;
            static constexpr MilliFunds COST_ATT_AP = 15'000'000, COST_TGT_AP = 10'000'000;
            static constexpr MilliFunds COST_C1_AP = 18'000'000, COST_C3_AP = 30'000'000;
            static constexpr MilliFunds COST_IND_AP = 25'000'000, COST_TANK_AP = 22'000'000, COST_FLAK_AP = 18'000'000;
            static constexpr double DMG_KILL_AP = 100.0;
            const bool ally1IsIndirect = (mode != LawAPMode::ResilientDirectPlusSuicidalDirect);
            const bool hasFlak = (mode != LawAPMode::SafeIndirectOnly);
            const MilliFunds ally1Cost = ally1IsIndirect ? COST_IND_AP : COST_TANK_AP;
            const TilePoint ally1Pos = ally1IsIndirect ? TilePoint{IND_X, 0} : TilePoint{TANK_X, 1};
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_AP; loc->height = H_AP;
            loc->grids = {makeGrid(W_AP, H_AP, [](int, int) { return 1; })};
            const qint32 attOwner = enemyMirror ? 1 : 0;
            const qint32 defOwner = enemyMirror ? 0 : 1;
            auto pAtt = makePawn(ID_ATT, {ATT_X, 0}, MP_ATT_AP, COST_ATT_AP, enemyMirror, false, 0, 0);
            auto pTgt = makePawn(ID_TGT, {TGT_X, 0}, 0, COST_TGT_AP, !enemyMirror, false, 0, 0);
            pTgt.hasNativeWeapon = false;
            auto pC1 = makePawn(ID_C1, {C1_X, 0}, MP_C1_AP, COST_C1_AP, !enemyMirror, false, 0, 0);
            auto pC3 = makePawn(ID_C3, {C3_X, 1}, MP_C3_AP, COST_C3_AP, !enemyMirror, false, 0, 0);
            auto pAlly1 = makePawn(ID_ALLY1, ally1Pos, MP_ALLY_AP, ally1Cost, enemyMirror, false, 0, 0);
            std::vector<CombatPawn> pawns{pAtt, pTgt, pC1, pC3, pAlly1};
            std::vector<KnownUnit> knowns{
                makeKnown({ATT_X, 0}, attOwner, MP_ATT_AP, 1, 1, true, true, false),
                makeKnown({TGT_X, 0}, defOwner, 0, 0, 0, false, false, false),
                makeKnown({C1_X, 0}, defOwner, MP_C1_AP, 1, 1, true, true, false),
                makeKnown({C3_X, 1}, defOwner, MP_C3_AP, 1, 1, true, true, false),
                makeKnown(ally1Pos, attOwner, MP_ALLY_AP, ally1IsIndirect ? IND_MIN_R : 1,
                          ally1IsIndirect ? IND_MAX_R : 1, true, !ally1IsIndirect, false)};
            std::vector<KnownUnitLink> links{
                {ID_ATT, {ATT_X, 0}}, {ID_TGT, {TGT_X, 0}}, {ID_C1, {C1_X, 0}},
                {ID_C3, {C3_X, 1}}, {ID_ALLY1, ally1Pos}};
            if (hasFlak)
            {
                pawns.push_back(makePawn(ID_FLAK, {FLAK_X, 0}, MP_ALLY_AP, COST_FLAK_AP, enemyMirror, false, 0, 0));
                knowns.push_back(makeKnown({FLAK_X, 0}, attOwner, MP_ALLY_AP, 1, 1, true, true, false));
                links.push_back({ID_FLAK, {FLAK_X, 0}});
            }
            loc->units = std::move(pawns);
            loc->weapon = [ally1IsIndirect, hasFlak](int a, int d, int dist) {
                if (a == 0 && d == 1 && dist == 1)
                    return DMG_KILL_AP;
                if (a == IDX_C1 && d == 0 && dist == 1)
                    return DMG_KILL_AP;
                if (a == IDX_ALLY1 && d == IDX_C1)
                {
                    if (ally1IsIndirect ? (dist >= IND_MIN_R && dist <= IND_MAX_R) : (dist == 1))
                        return DMG_KILL_AP;
                }
                if (hasFlak && a == IDX_FLAK && d == IDX_C1 && dist == 1)
                    return DMG_KILL_AP;
                if (a == IDX_C3 && dist == 1)
                {
                    if (hasFlak && d == IDX_FLAK)
                        return DMG_KILL_AP;
                    if (ally1IsIndirect && d == IDX_ALLY1)
                        return DMG_KILL_AP;
                }
                return 0.0;
            };
            const auto k = BattlefieldKnowledge::forTest(W_AP, H_AP, knowns);
            const auto field = makeEmptyField(W_AP);
            std::vector<AssignmentActor> actors;
            std::vector<int> rows;
            if (!enemyMirror)
            {
                actors.push_back({0, ID_ATT, {makePosCand(0, {ATT_X, 0}, {ATT_X, 0}, COST_ATT_AP)}});
                actors.push_back({IDX_ALLY1, ID_ALLY1, {makePosCand(IDX_ALLY1, ally1Pos, ally1Pos, ally1Cost)}});
                if (hasFlak)
                    actors.push_back({IDX_FLAK, ID_FLAK, {makePosCand(IDX_FLAK, {FLAK_X, 0}, {FLAK_X, 0}, COST_FLAK_AP)}});
                rows.assign(actors.size(), NO_STOCK_ROW);
            }
            else
            {
                actors.push_back({1, ID_TGT, {makePosCand(1, {TGT_X, 0}, {TGT_X, 0}, COST_TGT_AP)}});
                actors.push_back({IDX_C1, ID_C1, {makePosCand(IDX_C1, {C1_X, 0}, {C1_X, 0}, COST_C1_AP)}});
                actors.push_back({IDX_C3, ID_C3, {makePosCand(IDX_C3, {C3_X, 1}, {C3_X, 1}, COST_C3_AP)}});
                rows.assign(actors.size(), NO_STOCK_ROW);
            }
            const auto built = buildProb(subSess, links, actors, rows);
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AP, H_AP, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            const std::vector<int> zeros(actors.size(), 0);
            return ev.evaluate(zeros).forwardCoverage;
        }

        enum class LawAQMode
        {
            IndirectRingPass2,
            DirectAdjPass2,
            SpeedEvadePass2
        };

        MilliFunds evalLawAQDefOccGatePass2(
            std::uint64_t subSess, LawAQMode mode, bool placeTurn0Blocker, bool enemyMirror)
        {
            static constexpr int W_AQ = 16, H_AQ_TWO = 2, H_AQ_ONE = 1;
            static constexpr int IND_MIN_R_AQ = 2, IND_MAX_R_AQ = 3, MP_IND_AQ = 5;
            static constexpr int MP_DIR_AQ = 4, MP_COV_AQ = 1, MP_SLOW_AQ = 2, MP_FAST_AQ = 5;
            static constexpr qint32 ID_ATT_AQ = 8261, ID_TGT_AQ = 8262, ID_COV_AQ = 8263, ID_BLK_AQ = 8264;
            static constexpr MilliFunds COST_ATT_AQ = 12'000'000, COST_TGT_AQ = 10'000'000;
            static constexpr MilliFunds COST_COV_AQ = 15'000'000, COST_BLK_AQ = 1'000'000;
            static constexpr double DMG_KILL_AQ = 100.0;
            const int mapH = mode == LawAQMode::SpeedEvadePass2 ? H_AQ_ONE : H_AQ_TWO;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_AQ; loc->height = mapH;
            loc->grids = {makeGrid(W_AQ, mapH, [](int, int) { return 1; })};
            const qint32 attOwner = enemyMirror ? 1 : 0;
            const qint32 defOwner = enemyMirror ? 0 : 1;
            std::vector<CombatPawn> pawns;
            std::vector<KnownUnit> knowns;
            std::vector<KnownUnitLink> links;
            std::vector<AssignmentActor> actors;
            if (mode == LawAQMode::IndirectRingPass2)
            {
                static constexpr int ATT_X = 0, TGT_X = 12, COV_X = 13, BLK_ON_X = 9, BLK_OFF_X = 15;
                const TilePoint blkPos{placeTurn0Blocker ? BLK_ON_X : BLK_OFF_X, 0};
                // Cover at (13,1) with move=1 reaches ft=3 radius 4: covers all x>=10 ring tiles, leaving only (9,0) uncovered.
                auto pAtt = makePawn(ID_ATT_AQ, {ATT_X, 0}, MP_IND_AQ, COST_ATT_AQ, enemyMirror, false, 0, 0);
                auto pTgt = makePawn(ID_TGT_AQ, {TGT_X, 0}, 0, COST_TGT_AQ, !enemyMirror, false, 0, 0);
                pTgt.hasNativeWeapon = false;
                auto pCov = makePawn(ID_COV_AQ, {COV_X, 1}, MP_COV_AQ, COST_COV_AQ, !enemyMirror, false, 0, 0);
                static constexpr int MP_BLK_AQ = 3;
                auto pBlk = makePawn(ID_BLK_AQ, blkPos, MP_BLK_AQ, COST_BLK_AQ, !enemyMirror, false, 0, 0);
                pBlk.hasNativeWeapon = false;
                pawns = {pAtt, pTgt, pCov, pBlk};
                knowns = {
                    makeKnown({ATT_X, 0}, attOwner, MP_IND_AQ, IND_MIN_R_AQ, IND_MAX_R_AQ, true, false, false),
                    makeKnown({TGT_X, 0}, defOwner, 0, 0, 0, false, false, false),
                    makeKnown({COV_X, 1}, defOwner, MP_COV_AQ, 1, 1, true, true, false),
                    makeKnown(blkPos, defOwner, MP_BLK_AQ, 0, 0, false, false, false)};
                links = {{ID_ATT_AQ, {ATT_X, 0}}, {ID_TGT_AQ, {TGT_X, 0}}, {ID_COV_AQ, {COV_X, 1}}, {ID_BLK_AQ, blkPos}};
                loc->weapon = [](int a, int d, int dist) {
                    if (a == 0 && d == 1 && dist >= IND_MIN_R_AQ && dist <= IND_MAX_R_AQ)
                        return DMG_KILL_AQ;
                    if (a == 2 && d == 0 && dist == 1)
                        return DMG_KILL_AQ;
                    return 0.0;
                };
            }
            else if (mode == LawAQMode::DirectAdjPass2)
            {
                static constexpr int ATT_X = 0, TGT_X = 10, COV_X = 13, BLK_ON_X = 9, BLK_OFF_X = 15;
                const TilePoint blkPos{placeTurn0Blocker ? BLK_ON_X : BLK_OFF_X, 0};
                auto pAtt = makePawn(ID_ATT_AQ, {ATT_X, 0}, MP_DIR_AQ, COST_ATT_AQ, enemyMirror, false, 0, 0);
                auto pTgt = makePawn(ID_TGT_AQ, {TGT_X, 0}, 0, COST_TGT_AQ, !enemyMirror, false, 0, 0);
                pTgt.hasNativeWeapon = false;
                // Cover at (13,1) with move=1 reaches ft=3 radius 4: covers (11,0) and (10,1), leaving only (9,0) uncovered.
                auto pCov = makePawn(ID_COV_AQ, {COV_X, 1}, MP_COV_AQ, COST_COV_AQ, !enemyMirror, false, 0, 0);
                auto pBlk = makePawn(ID_BLK_AQ, blkPos, 0, COST_BLK_AQ, !enemyMirror, false, 0, 0);
                pBlk.hasNativeWeapon = false;
                pawns = {pAtt, pTgt, pCov, pBlk};
                knowns = {
                    makeKnown({ATT_X, 0}, attOwner, MP_DIR_AQ, 1, 1, true, true, false),
                    makeKnown({TGT_X, 0}, defOwner, 0, 0, 0, false, false, false),
                    makeKnown({COV_X, 1}, defOwner, MP_COV_AQ, 1, 1, true, true, false),
                    makeKnown(blkPos, defOwner, 0, 0, 0, false, false, false)};
                links = {{ID_ATT_AQ, {ATT_X, 0}}, {ID_TGT_AQ, {TGT_X, 0}}, {ID_COV_AQ, {COV_X, 1}}, {ID_BLK_AQ, blkPos}};
                loc->weapon = [](int a, int d, int dist) {
                    if (a == 0 && d == 1 && dist == 1)
                        return DMG_KILL_AQ;
                    if (a == 2 && d == 0 && dist == 1)
                        return DMG_KILL_AQ;
                    return 0.0;
                };
            }
            else
            {
                // SpeedEvadePass2: 1-row corridor, slow attacker (x=0, mp=2), faster target (x=10, mp=5),
                // Turn-0 blockers on (11,0)..(15,0) cannot trap target on multi-turn (ft>=2) evasion.
                static constexpr int ATT_X = 0, TGT_X = 10;
                auto pAtt = makePawn(ID_ATT_AQ, {ATT_X, 0}, MP_SLOW_AQ, COST_ATT_AQ, enemyMirror, false, 0, 0);
                auto pTgt = makePawn(ID_TGT_AQ, {TGT_X, 0}, MP_FAST_AQ, COST_TGT_AQ, !enemyMirror, false, 0, 0);
                pTgt.hasNativeWeapon = false;
                pawns = {pAtt, pTgt};
                knowns = {
                    makeKnown({ATT_X, 0}, attOwner, MP_SLOW_AQ, 1, 1, true, true, false),
                    makeKnown({TGT_X, 0}, defOwner, MP_FAST_AQ, 0, 0, false, false, false)};
                links = {{ID_ATT_AQ, {ATT_X, 0}}, {ID_TGT_AQ, {TGT_X, 0}}};
                if (placeTurn0Blocker)
                {
                    for (int bx = TGT_X + 1; bx < W_AQ; ++bx)
                    {
                        const qint32 bid = ID_BLK_AQ + (bx - TGT_X);
                        auto pB = makePawn(bid, {bx, 0}, 0, COST_BLK_AQ, !enemyMirror, false, 0, 0);
                        pB.hasNativeWeapon = false;
                        pawns.push_back(pB);
                        knowns.push_back(makeKnown({bx, 0}, defOwner, 0, 0, 0, false, false, false));
                        links.push_back({bid, {bx, 0}});
                    }
                }
                loc->weapon = [](int a, int d, int dist) {
                    return (a == 0 && d == 1 && dist == 1) ? DMG_KILL_AQ : 0.0;
                };
            }
            loc->units = pawns;
            for (std::size_t i = 0; i < pawns.size(); ++i)
            {
                if (!pawns[i].enemy)
                {
                    const TilePoint tile{knowns[i].x, knowns[i].y};
                    actors.push_back({static_cast<int>(i), links[i].engineUnitId,
                        {makePosCand(static_cast<int>(i), tile, tile, pawns[i].replacementCost)}});
                }
            }
            const std::vector<int> rows(actors.size(), NO_STOCK_ROW);
            const auto k = BattlefieldKnowledge::forTest(W_AQ, mapH, knowns);
            const auto field = makeEmptyField(W_AQ);
            const auto built = buildProb(subSess, links, actors, rows);
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AQ, mapH, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            const std::vector<int> zeros(actors.size(), 0);
            return ev.evaluate(zeros).forwardCoverage;
        }

        MilliFunds evalLawARSeeRiskScalingAndNoInfShadow(
            std::uint64_t subSess, bool addCheapChipper, bool enemyMirror)
        {
            // 4-ply chain where Ply 4 chooses between a heavy lethal responder (FLAK, cost $8.5M) and a cheap chipper (INF, cost $1M, 5% dmg).
            // Without horizon-scaled uRisk and Law AR ranking, INF (-0.55M) shadows FLAK (-0.625M unscaled) at Ply 4 and flips Ply-2 outcome.
            static constexpr int W_AR = 34, H_AR = 2;
            static constexpr int ATT_X = 6, TGT_X = 16, C1_X = 20, U2_X = 10, C3_X = 20, U4_X = 6, INF4_X = 10;
            static constexpr int MP_ATT_AR = 7, MP_C1_AR = 6, MP_U2_AR = 6, MP_C3_AR = 4, MP_U4_AR = 5, MP_INF_AR = 3;
            static constexpr int IDX_C1 = 2, IDX_U2 = 3, IDX_C3 = 4, IDX_U4 = 5, IDX_INF4 = 6;
            static constexpr qint32 ID_ATT = 8291, ID_TGT = 8292, ID_C1 = 8293, ID_U2 = 8294, ID_C3 = 8295, ID_U4 = 8296, ID_INF4 = 8297;
            static constexpr MilliFunds COST_ATT = 15'000'000, COST_TGT = 10'000'000;
            static constexpr MilliFunds COST_C1 = 18'000'000, COST_U2 = 16'000'000;
            static constexpr MilliFunds COST_C3 = 12'000'000, COST_U4 = 11'500'000, COST_INF_AR = 1'000'000;
            static constexpr double DMG_KILL_AR = 100.0, DMG_CHIP_AR = 5.0;
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_AR; loc->height = H_AR;
            loc->grids = {makeGrid(W_AR, H_AR, [](int, int) { return 1; })};
            const qint32 attOwner = enemyMirror ? 1 : 0;
            const qint32 defOwner = enemyMirror ? 0 : 1;
            auto pAtt = makePawn(ID_ATT, {ATT_X, 0}, MP_ATT_AR, COST_ATT, enemyMirror, false, 0, 0);
            auto pTgt = makePawn(ID_TGT, {TGT_X, 0}, 0, COST_TGT, !enemyMirror, false, 0, 0);
            pTgt.hasNativeWeapon = false;
            auto pC1 = makePawn(ID_C1, {C1_X, 0}, MP_C1_AR, COST_C1, !enemyMirror, false, 0, 0);
            auto pU2 = makePawn(ID_U2, {U2_X, 0}, MP_U2_AR, COST_U2, enemyMirror, false, 0, 0);
            auto pC3 = makePawn(ID_C3, {C3_X, 1}, MP_C3_AR, COST_C3, !enemyMirror, false, 0, 0);
            auto pU4 = makePawn(ID_U4, {U4_X, 1}, MP_U4_AR, COST_U4, enemyMirror, false, 0, 0);
            std::vector<CombatPawn> pawns{pAtt, pTgt, pC1, pU2, pC3, pU4};
            std::vector<KnownUnit> knowns{
                makeKnown({ATT_X, 0}, attOwner, MP_ATT_AR, 1, 1, true, true, false),
                makeKnown({TGT_X, 0}, defOwner, 0, 0, 0, false, false, false),
                makeKnown({C1_X, 0}, defOwner, MP_C1_AR, 1, 1, true, true, false),
                makeKnown({U2_X, 0}, attOwner, MP_U2_AR, 1, 1, true, true, false),
                makeKnown({C3_X, 1}, defOwner, MP_C3_AR, 1, 1, true, true, false),
                makeKnown({U4_X, 1}, attOwner, MP_U4_AR, 1, 1, true, true, false)};
            std::vector<KnownUnitLink> links{
                {ID_ATT, {ATT_X, 0}}, {ID_TGT, {TGT_X, 0}}, {ID_C1, {C1_X, 0}},
                {ID_U2, {U2_X, 0}}, {ID_C3, {C3_X, 1}}, {ID_U4, {U4_X, 1}}};
            if (addCheapChipper)
            {
                pawns.push_back(makePawn(ID_INF4, {INF4_X, 1}, MP_INF_AR, COST_INF_AR, enemyMirror, false, 0, 0));
                knowns.push_back(makeKnown({INF4_X, 1}, attOwner, MP_INF_AR, 1, 1, true, true, false));
                links.push_back({ID_INF4, {INF4_X, 1}});
            }
            loc->units = pawns;
            loc->weapon = [addCheapChipper](int a, int d, int dist) {
                if (dist != 1)
                    return 0.0;
                if (a == 0 && d == 1)
                    return DMG_KILL_AR;
                if (a == IDX_C1 && d == 0)
                    return DMG_KILL_AR;
                if (a == IDX_U2 && d == IDX_C1)
                    return DMG_KILL_AR;
                if (a == IDX_C3 && d == IDX_U2)
                    return DMG_KILL_AR;
                if (a == IDX_U4 && d == IDX_C3)
                    return DMG_KILL_AR;
                if (addCheapChipper && a == IDX_INF4 && d == IDX_C3)
                    return DMG_CHIP_AR;
                return 0.0;
            };
            std::vector<AssignmentActor> actors;
            for (std::size_t i = 0; i < pawns.size(); ++i)
            {
                if (!pawns[i].enemy)
                {
                    const TilePoint tile{knowns[i].x, knowns[i].y};
                    actors.push_back({static_cast<int>(i), links[i].engineUnitId,
                        {makePosCand(static_cast<int>(i), tile, tile, pawns[i].replacementCost)}});
                }
            }
            const std::vector<int> rows(actors.size(), NO_STOCK_ROW);
            const auto k = BattlefieldKnowledge::forTest(W_AR, H_AR, knowns);
            const auto field = makeEmptyField(W_AR);
            const auto built = buildProb(subSess, links, actors, rows);
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AR, H_AR, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            const std::vector<int> zeros(actors.size(), 0);
            return ev.evaluate(zeros).forwardCoverage;
        }

        enum class LawASMode
        {
            SingleDefender,
            DualWave,
            DualWaveWithIndependentTargets
        };

        MilliFunds evalLawASPly3WaveAndNonLocking(
            std::uint64_t subSess, LawASMode mode, bool enemyMirror)
        {
            static constexpr int W_AS = 32, H_AS = 5;
            static constexpr int ATT_X = 6, TGT_X = 16, C1_X = 20, U2_X = 10;
            static constexpr int D3A_X = 20, D3A_Y = 2, D3B_X = 22, D3B_Y = 2;
            static constexpr int SIDE_A_X = 20, SIDE_A_Y = 4, SIDE_B_X = 23, SIDE_B_Y = 4;
            static constexpr int MP_ATT_AS = 7, MP_C1_AS = 6, MP_U2_AS = 6, MP_D3_AS = 5;
            static constexpr int ARTY_MIN_AS = 2, ARTY_MAX_AS = 3;
            static constexpr int IDX_C1 = 2, IDX_U2 = 3, IDX_D3A = 4, IDX_D3B = 5, IDX_SA = 6, IDX_SB = 7;
            static constexpr qint32 ID_ATT = 8301, ID_TGT = 8302, ID_C1 = 8303, ID_U2 = 8304;
            static constexpr qint32 ID_D3A = 8305, ID_D3B = 8306, ID_SA = 8307, ID_SB = 8308;
            static constexpr MilliFunds COST_ATT = 15'000'000, COST_TGT = 10'000'000;
            static constexpr MilliFunds COST_C1 = 10'000'000, COST_U2 = 28'000'000;
            static constexpr MilliFunds COST_D3 = 6'000'000, COST_SIDE_TGT = 4'000'000;
            static constexpr double DMG_KILL_AS = 100.0, DMG_WAVE_CHIP_AS = 25.0;
            const bool hasD3B = (mode != LawASMode::SingleDefender);
            const bool hasSideTargets = (mode == LawASMode::DualWaveWithIndependentTargets);
            auto loc = std::make_shared<CombatTerrain>();
            loc->width = W_AS; loc->height = H_AS;
            loc->grids = {makeGrid(W_AS, H_AS, [](int, int) { return 1; })};
            const qint32 attOwner = enemyMirror ? 1 : 0;
            const qint32 defOwner = enemyMirror ? 0 : 1;
            auto pAtt = makePawn(ID_ATT, {ATT_X, 0}, MP_ATT_AS, COST_ATT, enemyMirror, false, 0, 0);
            auto pTgt = makePawn(ID_TGT, {TGT_X, 0}, 0, COST_TGT, !enemyMirror, false, 0, 0);
            pTgt.hasNativeWeapon = false;
            auto pC1 = makePawn(ID_C1, {C1_X, 0}, MP_C1_AS, COST_C1, !enemyMirror, false, 0, 0);
            auto pU2 = makePawn(ID_U2, {U2_X, 0}, MP_U2_AS, COST_U2, enemyMirror, false, 0, 0);
            auto pD3A = makePawn(ID_D3A, {D3A_X, D3A_Y}, MP_D3_AS, COST_D3, !enemyMirror, false, 0, 0);
            std::vector<CombatPawn> pawns{pAtt, pTgt, pC1, pU2, pD3A};
            std::vector<KnownUnit> knowns{
                makeKnown({ATT_X, 0}, attOwner, MP_ATT_AS, 1, 1, true, true, false),
                makeKnown({TGT_X, 0}, defOwner, 0, 0, 0, false, false, false),
                makeKnown({C1_X, 0}, defOwner, MP_C1_AS, 1, 1, true, true, false),
                makeKnown({U2_X, 0}, attOwner, MP_U2_AS, 1, 1, true, true, false),
                makeKnown({D3A_X, D3A_Y}, defOwner, MP_D3_AS, ARTY_MIN_AS, ARTY_MAX_AS, true, false, false)};
            std::vector<KnownUnitLink> links{
                {ID_ATT, {ATT_X, 0}}, {ID_TGT, {TGT_X, 0}}, {ID_C1, {C1_X, 0}},
                {ID_U2, {U2_X, 0}}, {ID_D3A, {D3A_X, D3A_Y}}};
            if (hasD3B)
            {
                pawns.push_back(makePawn(ID_D3B, {D3B_X, D3B_Y}, MP_D3_AS, COST_D3, !enemyMirror, false, 0, 0));
                knowns.push_back(makeKnown({D3B_X, D3B_Y}, defOwner, MP_D3_AS, ARTY_MIN_AS, ARTY_MAX_AS, true, false, false));
                links.push_back({ID_D3B, {D3B_X, D3B_Y}});
            }
            if (hasSideTargets)
            {
                auto pSA = makePawn(ID_SA, {SIDE_A_X, SIDE_A_Y}, 0, COST_SIDE_TGT, enemyMirror, false, 0, 0);
                auto pSB = makePawn(ID_SB, {SIDE_B_X, SIDE_B_Y}, 0, COST_SIDE_TGT, enemyMirror, false, 0, 0);
                pSA.hasNativeWeapon = false;
                pSB.hasNativeWeapon = false;
                pawns.push_back(pSA);
                pawns.push_back(pSB);
                knowns.push_back(makeKnown({SIDE_A_X, SIDE_A_Y}, attOwner, 0, 0, 0, false, false, false));
                knowns.push_back(makeKnown({SIDE_B_X, SIDE_B_Y}, attOwner, 0, 0, 0, false, false, false));
                links.push_back({ID_SA, {SIDE_A_X, SIDE_A_Y}});
                links.push_back({ID_SB, {SIDE_B_X, SIDE_B_Y}});
            }
            loc->units = pawns;
            loc->weapon = [hasD3B, hasSideTargets](int a, int d, int dist) {
                if (a == 0 && d == 1 && dist == 1)
                    return DMG_KILL_AS;
                if (a == IDX_C1 && d == 0 && dist == 1)
                    return DMG_KILL_AS;
                if (a == IDX_U2 && d == IDX_C1 && dist == 1)
                    return DMG_KILL_AS;
                if (dist >= ARTY_MIN_AS && dist <= ARTY_MAX_AS)
                {
                    if ((a == IDX_D3A || (hasD3B && a == IDX_D3B)) && d == IDX_U2)
                        return DMG_WAVE_CHIP_AS;
                    if (hasSideTargets && a == IDX_D3A && d == IDX_SA)
                        return DMG_KILL_AS;
                    if (hasSideTargets && hasD3B && a == IDX_D3B && d == IDX_SB)
                        return DMG_KILL_AS;
                }
                return 0.0;
            };
            std::vector<AssignmentActor> actors;
            for (std::size_t i = 0; i < pawns.size(); ++i)
            {
                if (!pawns[i].enemy)
                {
                    const TilePoint tile{knowns[i].x, knowns[i].y};
                    actors.push_back({static_cast<int>(i), links[i].engineUnitId,
                        {makePosCand(static_cast<int>(i), tile, tile, pawns[i].replacementCost)}});
                }
            }
            const std::vector<int> rows(actors.size(), NO_STOCK_ROW);
            const auto k = BattlefieldKnowledge::forTest(W_AS, H_AS, knowns);
            const auto field = makeEmptyField(W_AS);
            const auto built = buildProb(subSess, links, actors, rows);
            std::int64_t work = TEST_WORK; loc->workLeft = &work; const ReplyBoard board = mkBoard(W_AS, H_AS, loc);
            UnifiedTeamEvaluator ev(*built.problem, k, field, {}, *loc, board, 1, work, neutralHqFn(), zeroSlotsFn());
            const std::vector<int> zeros(actors.size(), 0);
            return ev.evaluate(zeros).forwardCoverage;
        }

        void testV515CommitAkmLaws(ExpectFn expect)
        {
            // Law T (Commit AM, v515-pass2-dropped-shooter-reopt): Cover-dropped high-cost shooter cannot rob teammates of a profitable target.
            {
                static constexpr int MEGA_NEAR_X_T = 3, MEGA_FAR_X_T = 0;
                static constexpr std::uint64_t SESS_T_FAR = 7910U, SESS_T_NEAR = 7912U;
                const MilliFunds farFwd = evalLawTPass2Reopt(SESS_T_FAR, MEGA_FAR_X_T);
                const MilliFunds nearFwd = evalLawTPass2Reopt(SESS_T_NEAR, MEGA_NEAR_X_T);
                const std::string ltMsg = "v5.15(Law T): Pass-2 dropped-shooter re-opt preserves teammate reclaim [far=" +
                    std::to_string(farFwd) + " near=" + std::to_string(nearFwd) + "]";
                expect(farFwd > 0 && nearFwd == farFwd, ltMsg.c_str());
            }
            // Law U (Commit AN, v515-transport-imminent-barrier-evac): Same-landmass distant multi-turn threats earn $0 transport evac refund.
            {
                static constexpr int EN_OV2_X_U = 3, EN_OV3_X_U = 0;
                static constexpr std::uint64_t SESS_U_SAFE = 7920U, SESS_U_OV2 = 7922U, SESS_U_OV3 = 7924U;
                const MilliFunds safeVal = evalLawUSameLandmassEvac(SESS_U_SAFE, -1);
                const MilliFunds ov2Val = evalLawUSameLandmassEvac(SESS_U_OV2, EN_OV2_X_U);
                const MilliFunds ov3Val = evalLawUSameLandmassEvac(SESS_U_OV3, EN_OV3_X_U);
                const std::string luMsg = "v5.15(Law U): same-landmass transport evac refund is $0 for ovTurn>=2 threats [safe=" +
                    std::to_string(safeVal) + " ov2=" + std::to_string(ov2Val) + " ov3=" + std::to_string(ov3Val) + "]";
                expect(safeVal == 0 && ov2Val == 0 && ov3Val == 0, luMsg.c_str());
            }
            // Law V (Commit AK + Commit BL): Mobile friendly vacates F1 square (1-step, full 1-turn pass-through, and arbitrary-length displacement chain) and retreat earns no phantom profit.
            {
                static constexpr int RET_FWD_X_VB = 3, RET_BACK_X_VB = 0, MP_PASS_3 = 3;
                static constexpr std::uint64_t SESS_VA_IMM = 7930U, SESS_VA_MOB = 7932U;
                static constexpr std::uint64_t SESS_VC_P2 = 7934U, SESS_VC_P3 = 7936U, SESS_VC_C2 = 7938U, SESS_VC_C3 = 7939U;
                static constexpr std::uint64_t SESS_VB_FWD = 7940U, SESS_VB_BACK = 7942U;
                const F1RetaliationResult f1Imm = evalLawV1AF1Vacate(SESS_VA_IMM, 0);
                const F1RetaliationResult f1Mob = evalLawV1AF1Vacate(SESS_VA_MOB, 1);
                const F1RetaliationResult f1PassShort = evalLawV1AChainVacate(SESS_VC_P2, 2, 0, 0);
                const F1RetaliationResult f1PassOk = evalLawV1AChainVacate(SESS_VC_P3, MP_PASS_3, 0, 0);
                const F1RetaliationResult f1ChainBlk = evalLawV1AChainVacate(SESS_VC_C2, 1, 1, 0);
                const F1RetaliationResult f1Chain3 = evalLawV1AChainVacate(SESS_VC_C3, 1, 1, 1);
                const MilliFunds fwdEcon = evalLawV1BDeterrenceClosure(SESS_VB_FWD, RET_FWD_X_VB);
                const MilliFunds backEcon = evalLawV1BDeterrenceClosure(SESS_VB_BACK, RET_BACK_X_VB);
                const std::string lvMsg = "v5.15(Law V): F1 friendly vacate (1-step + 3-tile pass-through + 3-hop chain) unlocks deterrence and retreat earns no phantom bait profit [immF1=" +
                    std::to_string(f1Imm.minimaxTotal) + " mobF1=" + std::to_string(f1Mob.minimaxTotal) +
                    " pass2/3=" + std::to_string(f1PassShort.minimaxTotal) + "/" + std::to_string(f1PassOk.minimaxTotal) +
                    " ch2/3=" + std::to_string(f1ChainBlk.minimaxTotal) + "/" + std::to_string(f1Chain3.minimaxTotal) +
                    " fwd=" + std::to_string(fwdEcon) + " back=" + std::to_string(backEcon) + "]";
                expect(f1Imm.minimaxTotal == 0 && f1Imm.deterredShooters.empty() &&
                       f1Mob.minimaxTotal > 0 && !f1Mob.deterredShooters.empty() &&
                       f1PassShort.minimaxTotal == 0 && f1PassOk.minimaxTotal > 0 &&
                       f1ChainBlk.minimaxTotal == 0 && f1Chain3.minimaxTotal > 0 &&
                       fwdEcon >= backEcon, lvMsg.c_str());
            }
            // Law W (Commit AL, v515-causal-ourf1-to-oppf1): Enemy killed to 0 HP in ourF1 fires no zombie shot in oppF1 under live eval.actors.
            {
                static constexpr double KILL_DMG_W = 120.0, EN_CHIP_W = 10.0;
                static constexpr std::uint64_t SESS_W_NO = 7950U, SESS_W_KILL = 7952U, SESS_W_ALIVE = 7954U;
                const MilliFunds noThreatFwd = evalLawWCausalOurF1ToOppF1(SESS_W_NO, KILL_DMG_W, 0.0);
                const MilliFunds killedThreatFwd = evalLawWCausalOurF1ToOppF1(SESS_W_KILL, KILL_DMG_W, EN_CHIP_W);
                const MilliFunds aliveThreatFwd = evalLawWCausalOurF1ToOppF1(SESS_W_ALIVE, 0.0, EN_CHIP_W);
                const std::string lwMsg = "v5.15(Law W): causal ourF1 kill prevents zombie oppF1 penalty while live enemy still punishes [noThr=" +
                    std::to_string(noThreatFwd) + " killThr=" + std::to_string(killedThreatFwd) +
                    " aliveThr=" + std::to_string(aliveThreatFwd) + "]";
                expect(noThreatFwd > 0 && killedThreatFwd == noThreatFwd && aliveThreatFwd < 0, lwMsg.c_str());
            }
            // Law X (Commits AO + AP + AQ): Foot-vs-APC capture conservation holds across BOTH Enemy HQ and Neutral City when guard is overmatched, with zero HQ scalar resurrection.
            {
                static constexpr std::uint64_t SESS_X_HQ = 7960U, SESS_X_NOCASC = 7962U, SESS_X_CITY = 7970U;
                const auto [hqWalk, hqLoad] = evalLawXEnemyHqConservation(SESS_X_HQ, true);
                const auto [noCascWalk, noCascLoad] = evalLawXEnemyHqConservation(SESS_X_NOCASC, false);
                const auto [cityWalk, cityLoad] = evalLawXNeutralCityConservation(SESS_X_CITY);
                const std::string lxMsg = "v5.15(Law X): foot-vs-APC conservation holds on overmatched Enemy HQ & Neutral City with zero HQ scalar resurrection [hqStk=" +
                    std::to_string(hqWalk.postReplyStock) + " hqTr=" + std::to_string(hqWalk.transportValue) +
                    " hqFwd=" + std::to_string(hqWalk.forwardCoverage) + " hqW=" + std::to_string(hqWalk.worstEconomicValue) +
                    " hqLoadStk=" + std::to_string(hqLoad.postReplyStock) + " hqLoadTr=" + std::to_string(hqLoad.transportValue) +
                    " hqLoadW=" + std::to_string(hqLoad.worstEconomicValue) +
                    " noCascTr=" + std::to_string(noCascLoad.transportValue) +
                    " cityStk=" + std::to_string(cityWalk.postReplyStock) +
                    " cityW=" + std::to_string(cityWalk.worstEconomicValue) +
                    " cityLoadTr=" + std::to_string(cityLoad.transportValue) +
                    " cityLoadW=" + std::to_string(cityLoad.worstEconomicValue) + "]";
                expect(hqWalk.valid && hqLoad.valid && noCascWalk.valid && noCascLoad.valid &&
                       cityWalk.valid && cityLoad.valid &&
                       hqWalk.postReplyStock > 0 && hqWalk.worstEconomicValue >= hqLoad.worstEconomicValue &&
                       noCascLoad.transportValue == 0 &&
                       cityWalk.postReplyStock > 0 && cityWalk.worstEconomicValue >= cityLoad.worstEconomicValue,
                       lxMsg.c_str());
            }
            // Law Y (Commit AR, v515-transport-geo-subturn-mp): Sub-turn embark MP monotonicity and >mv docked-turn jump with sailExtra >= 1.
            {
                static constexpr std::uint64_t SESS_Y = 7975U;
                const LawYDistances ly = evalLawYSubTurnGeo(SESS_Y);
                const std::string lyMsg = "v5.15(Law Y): transportObjectivePathDistance preserves strict sub-turn MP order and >mv docked jump [d6=" +
                    std::to_string(ly.d6) + " d4=" + std::to_string(ly.d4) +
                    " d1=" + std::to_string(ly.d1) + " d0=" + std::to_string(ly.d0) + "]";
                expect(ly.d6 > ly.d4 && ly.d4 > ly.d1 && ly.d1 > ly.d0 && (ly.d1 - ly.d0) > MP_TANK, lyMsg.c_str());
            }
            // Law Z (Commit AS, v515-zero-prod-income-ssot): Zero-production enemy towns earn 0 ferry cash and enemy HQ ferry equals foot stock on same finish turn.
            {
                static constexpr std::uint64_t SESS_Z_TOWN = 7985U, SESS_Z_HQ = 7980U;
                const MilliFunds townTr = evalLawZZeroProdEnemyTownTr(SESS_Z_TOWN);
                const auto [hqWalkZ, hqLoadZ] = evalLawZZeroProdEnemyHqParity(SESS_Z_HQ);
                const std::string lzMsg = "v5.15(Law Z): zero-production enemy town has 0 ferry value and enemy HQ ferry matches foot stock on tied finish [townTr=" +
                    std::to_string(townTr) + " walkStk=" + std::to_string(hqWalkZ.postReplyStock) +
                    " loadTr=" + std::to_string(hqLoadZ.transportValue) + "]";
                expect(townTr == 0 && hqWalkZ.valid && hqLoadZ.valid &&
                       hqWalkZ.postReplyStock > 0 && hqLoadZ.transportValue == hqWalkZ.postReplyStock,
                       lzMsg.c_str());
            }
            // Law AA (Commit AT, v515-capper-sim-per-turn-overmatch): Guard alive at firstStrikeTurn=2 is clamped to 0 HP on ovTurn=3 so chipped capper finishes symmetrically.
            {
                static constexpr std::uint64_t SESS_AA_OWN = 7990U, SESS_AA_EN = 7994U;
                const auto [ownNoOv, ownWithOv] = evalLawAAPerTurnOvermatch(SESS_AA_OWN, false);
                const auto [enNoOv, enWithOv] = evalLawAAPerTurnOvermatch(SESS_AA_EN, true);
                const std::string laaMsg = "v5.15(Law AA): per-turn overmatch in capture sim clamps guard to 0 HP on ovTurn>firstStrikeTurn symmetrically [ownNoOv=" +
                    std::to_string(ownNoOv) + " ownWithOv=" + std::to_string(ownWithOv) +
                    " enNoOv=" + std::to_string(enNoOv) + " enWithOv=" + std::to_string(enWithOv) + "]";
                expect(ownNoOv == 0 && ownWithOv > 0 && enNoOv == 0 && enWithOv == ownWithOv, laaMsg.c_str());
            }
            // Law AB (Commit AU, v515-cover-penalty-att-live-cap): 3 lethal cover defenders cannot inflict more cover penalty than attacker live cap (matches 1 lethal cover symmetrically).
            {
                static constexpr std::uint64_t SESS_AB_O1 = 8000U, SESS_AB_O3 = 8002U, SESS_AB_E1 = 8004U, SESS_AB_E3 = 8006U;
                const MilliFunds ownC1 = evalLawABCoverCap(SESS_AB_O1, 1, false);
                const MilliFunds ownC3 = evalLawABCoverCap(SESS_AB_O3, IDX_3, false);
                const MilliFunds enC1 = evalLawABCoverCap(SESS_AB_E1, 1, true);
                const MilliFunds enC3 = evalLawABCoverCap(SESS_AB_E3, IDX_3, true);
                const std::string labMsg = "v5.15(Law AB): multi-defender cover penalty is capped at attacker live total cap symmetrically [ownC1=" +
                    std::to_string(ownC1) + " ownC3=" + std::to_string(ownC3) +
                    " enC1=" + std::to_string(enC1) + " enC3=" + std::to_string(enC3) + "]";
                expect(ownC1 > 0 && ownC3 == ownC1 && enC1 < 0 && enC3 == enC1, labMsg.c_str());
            }
            // Law AC (Commit AV, v515-indirect-later-turn-safe-fire): Covered moving indirect evaluates safe later-turn ring tile so staying closer never loses to retreating backwards.
            {
                static constexpr int ART_CLOSE_X = 6, ART_BACK_X = 4;
                static constexpr std::uint64_t SESS_AC_OC = 8010U, SESS_AC_OB = 8012U, SESS_AC_EC = 8014U, SESS_AC_EB = 8016U;
                const MilliFunds ownClose = evalLawACIndirectLaterTurn(SESS_AC_OC, ART_CLOSE_X, false);
                const MilliFunds ownBack = evalLawACIndirectLaterTurn(SESS_AC_OB, ART_BACK_X, false);
                const MilliFunds enClose = evalLawACIndirectLaterTurn(SESS_AC_EC, ART_CLOSE_X, true);
                const MilliFunds enBack = evalLawACIndirectLaterTurn(SESS_AC_EB, ART_BACK_X, true);
                const std::string lacMsg = "v5.15(Law AC): moving indirect evaluates later-turn safe ring tiles so advancing never loses to retreating symmetrically [ownClose=" +
                    std::to_string(ownClose) + " ownBack=" + std::to_string(ownBack) +
                    " enClose=" + std::to_string(enClose) + " enBack=" + std::to_string(enBack) + "]";
                expect(ownClose > 0 && ownClose >= ownBack && enClose < 0 && enClose <= enBack, lacMsg.c_str());
            }
            // Law AD (Commit AW, v515-pass2-arc-reopt-and-penalized-yield): Per-arc reopt rescues multi-hop safe fallback C after dropped A,B and penalized shooter yields shared target symmetrically.
            {
                static constexpr MilliFunds MIN_MULTIHOP_AD = 11'000'000;
                static constexpr std::uint64_t SESS_AD_H_O = 8020U, SESS_AD_H_E = 8022U;
                static constexpr std::uint64_t SESS_AD_Y_O0 = 8030U, SESS_AD_Y_O1 = 8032U;
                static constexpr std::uint64_t SESS_AD_Y_E0 = 8034U, SESS_AD_Y_E1 = 8036U;
                const MilliFunds hopOwn = evalLawADMultiHopFallback(SESS_AD_H_O, false);
                const MilliFunds hopEn = evalLawADMultiHopFallback(SESS_AD_H_E, true);
                const MilliFunds yOwn0 = evalLawADPenalizedYield(SESS_AD_Y_O0, false, false);
                const MilliFunds yOwn1 = evalLawADPenalizedYield(SESS_AD_Y_O1, true, false);
                const MilliFunds yEn0 = evalLawADPenalizedYield(SESS_AD_Y_E0, false, true);
                const MilliFunds yEn1 = evalLawADPenalizedYield(SESS_AD_Y_E1, true, true);
                const std::string ladMsg = "v5.15(Law AD): per-arc reopt reaches multi-hop safe fallback and penalized shooter yields shared target symmetrically [hopO=" +
                    std::to_string(hopOwn) + " hopE=" + std::to_string(hopEn) +
                    " yO0=" + std::to_string(yOwn0) + " yO1=" + std::to_string(yOwn1) +
                    " yE0=" + std::to_string(yEn0) + " yE1=" + std::to_string(yEn1) + "]";
                expect(hopOwn >= MIN_MULTIHOP_AD && hopEn == -hopOwn &&
                       yOwn0 > 0 && yOwn1 >= yOwn0 && yEn0 == -yOwn0 && yEn1 <= yEn0, ladMsg.c_str());
            }
            // Law AE (Commit AX + Commit BM): F1 retaliation is invariant to shot order, solves 2-hop/3-hop/3-cycle coupled swaps (100% and partial-cap), and prefers 2-on-1 focus fire.
            {
                static constexpr MilliFunds EXP_ORD_TOTAL = 14'000'000;
                static constexpr MilliFunds EXP_SWAP_FULL = 14'700'000;
                static constexpr MilliFunds EXP_SWAP_PART = 14'500'000;
                static constexpr MilliFunds EXP_FOCUS = 14'400'000;
                static constexpr MilliFunds EXP_THREE_HOP = 25'000'000;
                static constexpr MilliFunds EXP_THREE_CYC = 27'400'000;
                static constexpr std::uint64_t SESS_AE_O0 = 8040U, SESS_AE_O1 = 8042U;
                static constexpr std::uint64_t SESS_AE_SF0 = 8050U, SESS_AE_SF1 = 8052U;
                static constexpr std::uint64_t SESS_AE_SP0 = 8054U, SESS_AE_SP1 = 8056U;
                static constexpr std::uint64_t SESS_AE_F0 = 8060U, SESS_AE_F1 = 8062U;
                static constexpr std::uint64_t SESS_AE_H0 = 8064U, SESS_AE_H1 = 8065U;
                static constexpr std::uint64_t SESS_AE_C0 = 8066U, SESS_AE_C1 = 8067U;
                const F1RetaliationResult ordFwd = evalLawAEOrderInvariance(SESS_AE_O0, false);
                const F1RetaliationResult ordRev = evalLawAEOrderInvariance(SESS_AE_O1, true);
                const F1RetaliationResult swFull0 = evalLawAEBipartiteSwap(SESS_AE_SF0, false, false);
                const F1RetaliationResult swFull1 = evalLawAEBipartiteSwap(SESS_AE_SF1, false, true);
                const F1RetaliationResult swPart0 = evalLawAEBipartiteSwap(SESS_AE_SP0, true, false);
                const F1RetaliationResult swPart1 = evalLawAEBipartiteSwap(SESS_AE_SP1, true, true);
                const F1RetaliationResult foc0 = evalLawAEFocusFire(SESS_AE_F0, false);
                const F1RetaliationResult foc1 = evalLawAEFocusFire(SESS_AE_F1, true);
                const F1RetaliationResult hop30 = evalLawAEThreeHopAndThreeCycle(SESS_AE_H0, false, false);
                const F1RetaliationResult hop31 = evalLawAEThreeHopAndThreeCycle(SESS_AE_H1, false, true);
                const F1RetaliationResult cyc30 = evalLawAEThreeHopAndThreeCycle(SESS_AE_C0, true, false);
                const F1RetaliationResult cyc31 = evalLawAEThreeHopAndThreeCycle(SESS_AE_C1, true, true);
                const std::string laeMsg = "v5.15(Law AE): F1 retaliation is order-invariant and solves 2/3-hop + 3-cycle swaps + focus fire [ord=" +
                    std::to_string(ordFwd.total) + "/" + std::to_string(ordRev.total) +
                    " swFull=" + std::to_string(swFull0.total) + "/" + std::to_string(swFull1.total) +
                    " swPart=" + std::to_string(swPart0.total) + "/" + std::to_string(swPart1.total) +
                    " foc=" + std::to_string(foc0.total) + "/" + std::to_string(foc1.total) +
                    " hop3=" + std::to_string(hop30.total) + "/" + std::to_string(hop31.total) +
                    " cyc3=" + std::to_string(cyc30.total) + "/" + std::to_string(cyc31.total) + "]";
                expect(ordFwd.total == EXP_ORD_TOTAL && ordRev.total == EXP_ORD_TOTAL &&
                       ordFwd.deterredShooters == ordRev.deterredShooters &&
                       swFull0.total == EXP_SWAP_FULL && swFull1.total == EXP_SWAP_FULL &&
                       swPart0.total == EXP_SWAP_PART && swPart1.total == EXP_SWAP_PART &&
                       foc0.total == EXP_FOCUS && foc1.total == EXP_FOCUS &&
                       hop30.total == EXP_THREE_HOP && hop31.total == EXP_THREE_HOP &&
                       cyc30.total == EXP_THREE_CYC && cyc31.total == EXP_THREE_CYC, laeMsg.c_str());
            }
            // Law AF (Commit AY, v515-per-component-deterrence-closure): Two-level deterrence keeps profitable South kill while deterring ONLY unprofitable North focus-fire wave in both disjoint and shared-retaliator theaters.
            {
                static constexpr MilliFunds SOUTH_KILL_AF = 6'000'000;
                // Deterred North lures R_shared into F1 on South (+1M), leaving T_north uncovered on E1 (-9M): -6M + 1M - 9M = -14M.
                static constexpr MilliFunds SHARED_PIVOT_NET_AF = 14'000'000;
                static constexpr std::uint64_t SESS_AF_N = 8070U, SESS_AF_DISJ = 8072U, SESS_AF_SH = 8074U;
                const MilliFunds northOnly = evalLawAFMultiTheaterDeterrence(SESS_AF_N, false, false);
                const MilliFunds disjBoth = evalLawAFMultiTheaterDeterrence(SESS_AF_DISJ, true, false);
                const MilliFunds shBoth = evalLawAFMultiTheaterDeterrence(SESS_AF_SH, true, true);
                const std::string lafMsg = "v5.15(Law AF): per-component/coordinate deterrence isolates North deterrence from South kill (disjoint + shared-retaliator) [northOnly=" +
                    std::to_string(northOnly) + " disjBoth=" + std::to_string(disjBoth) +
                    " shBoth=" + std::to_string(shBoth) + "]";
                expect(northOnly == 0 && disjBoth == (northOnly - SOUTH_KILL_AF) &&
                       shBoth == (northOnly - SHARED_PIVOT_NET_AF), lafMsg.c_str());
            }
            // Law AG (Commit AZ, v515-pass2-cover-profit-density-and-monotonicity): Weakening cover so an earlier-turn attacker becomes weakly positive never lowers contested-target forward score symmetrically.
            {
                static constexpr std::uint64_t SESS_AG_OS = 8080U, SESS_AG_OW = 8082U;
                static constexpr std::uint64_t SESS_AG_ES = 8084U, SESS_AG_EW = 8086U;
                const MilliFunds ownStrong = evalLawAGCoverMonotonicity(SESS_AG_OS, false, false);
                const MilliFunds ownWeak = evalLawAGCoverMonotonicity(SESS_AG_OW, true, false);
                const MilliFunds enStrong = evalLawAGCoverMonotonicity(SESS_AG_ES, false, true);
                const MilliFunds enWeak = evalLawAGCoverMonotonicity(SESS_AG_EW, true, true);
                const std::string lagMsg = "v5.15(Law AG): weakening cover on contested target is monotone (no weakly-positive crowding inversion) symmetrically [ownS=" +
                    std::to_string(ownStrong) + " ownW=" + std::to_string(ownWeak) +
                    " enS=" + std::to_string(enStrong) + " enW=" + std::to_string(enWeak) + "]";
                expect(ownStrong > 0 && ownWeak >= ownStrong &&
                       enStrong == -ownStrong && enWeak <= enStrong && enWeak == -ownWeak, lagMsg.c_str());
            }
            // Law AH (Commit BA, v515-e0flee-f1-scope-pass2-continuity): Advancing into F1 threat range never teleports mobile enemies away or into Pass-2 cover over teammates.
            {
                static constexpr int HELI_FAR_X = 0, HELI_NEAR_X = 2, AA_FAR_X = 17, AA_NEAR_X = 14;
                static constexpr std::uint64_t SESS_AH_HF = 8090U, SESS_AH_HN = 8092U;
                static constexpr std::uint64_t SESS_AH_AF = 8094U, SESS_AH_AN = 8096U;
                const MilliFunds heliFar = evalLawAHE0FleeContinuity(SESS_AH_HF, HELI_FAR_X);
                const MilliFunds heliNear = evalLawAHE0FleeContinuity(SESS_AH_HN, HELI_NEAR_X);
                const MilliFunds aaFar = evalLawAHE0FleeNoCoverTeleport(SESS_AH_AF, AA_FAR_X);
                const MilliFunds aaNear = evalLawAHE0FleeNoCoverTeleport(SESS_AH_AN, AA_NEAR_X);
                const std::string lahMsg = "v5.15(Law AH): advancing into F1 reach never drops Pass-2 value via E0 flee teleport or cover jump [hFar=" +
                    std::to_string(heliFar) + " hNear=" + std::to_string(heliNear) +
                    " aaFar=" + std::to_string(aaFar) + " aaNear=" + std::to_string(aaNear) + "]";
                expect(heliFar > 0 && heliNear >= heliFar && aaFar > 0 && aaNear >= aaFar, lahMsg.c_str());
            }
            // Law AI (Commit BC, v515-indirect-ring-occ-cover-fallback): Occupying an indirect's frontier firing ring tile never drops cover penalty to zero symmetrically.
            {
                static constexpr int COV_OPEN_X = 2, COV_RING_X = 3;
                static constexpr std::uint64_t SESS_AI_ON = 8100U, SESS_AI_OO = 8102U, SESS_AI_OS = 8104U, SESS_AI_OB = 8106U;
                static constexpr std::uint64_t SESS_AI_EN = 8108U, SESS_AI_EO = 8110U, SESS_AI_ES = 8112U, SESS_AI_EB = 8114U;
                const MilliFunds ownNoCov = evalLawAIIndirectRingOccFallback(SESS_AI_ON, COV_OPEN_X, false, false, false);
                const MilliFunds ownOpen = evalLawAIIndirectRingOccFallback(SESS_AI_OO, COV_OPEN_X, false, true, false);
                const MilliFunds ownSelfOcc = evalLawAIIndirectRingOccFallback(SESS_AI_OS, COV_RING_X, false, true, false);
                const MilliFunds ownBlkOcc = evalLawAIIndirectRingOccFallback(SESS_AI_OB, COV_OPEN_X, true, true, false);
                const MilliFunds enNoCov = evalLawAIIndirectRingOccFallback(SESS_AI_EN, COV_OPEN_X, false, false, true);
                const MilliFunds enOpen = evalLawAIIndirectRingOccFallback(SESS_AI_EO, COV_OPEN_X, false, true, true);
                const MilliFunds enSelfOcc = evalLawAIIndirectRingOccFallback(SESS_AI_ES, COV_RING_X, false, true, true);
                const MilliFunds enBlkOcc = evalLawAIIndirectRingOccFallback(SESS_AI_EB, COV_OPEN_X, true, true, true);
                const std::string laiMsg = "v5.15(Law AI): indirect frontier ring occupation never drops cover to zero symmetrically [ownNoCov=" +
                    std::to_string(ownNoCov) + " ownOpen=" + std::to_string(ownOpen) +
                    " ownSelf=" + std::to_string(ownSelfOcc) + " ownBlk=" + std::to_string(ownBlkOcc) +
                    " enNoCov=" + std::to_string(enNoCov) + " enOpen=" + std::to_string(enOpen) +
                    " enSelf=" + std::to_string(enSelfOcc) + " enBlk=" + std::to_string(enBlkOcc) + "]";
                expect(ownNoCov < 0 && ownOpen == 0 && ownSelfOcc == 0 && ownBlkOcc == 0 &&
                       enNoCov == -ownNoCov && enOpen == 0 && enSelfOcc == 0 && enBlkOcc == 0, laiMsg.c_str());
            }
            // Law AJ (Commit BD, v515-causal-f1-moved-ready-turn-and-minimax): F1-moved defenders cannot be time-travel hit via effReadyTurn=1, and per-shooter F1 bait exclusion deters suicidal Turn-1 strikes while keeping clean teammates symmetrically.
            {
                static constexpr int COV_CLOSE_X = 2, COV_BACK_X = 0;
                static constexpr MilliFunds BAIT_CHEAP = 4'000'000, BAIT_RICH = 17'000'000;
                static constexpr MilliFunds EXP_CLEAN_ONLY = 4'500'000, EXP_RICH_F1_NET = 900'000;
                static constexpr std::uint64_t SESS_AJ_OC = 8120U, SESS_AJ_OB = 8122U, SESS_AJ_OM = 8124U, SESS_AJ_OR = 8126U;
                static constexpr std::uint64_t SESS_AJ_EC = 8128U, SESS_AJ_EB = 8130U, SESS_AJ_EM = 8132U, SESS_AJ_ER = 8134U;
                const MilliFunds ownClose = evalLawAJF1BaitAndMulti(SESS_AJ_OC, COV_CLOSE_X, false, BAIT_CHEAP, false);
                const MilliFunds ownBack = evalLawAJF1BaitAndMulti(SESS_AJ_OB, COV_BACK_X, false, BAIT_CHEAP, false);
                const MilliFunds ownMulti = evalLawAJF1BaitAndMulti(SESS_AJ_OM, COV_CLOSE_X, true, BAIT_CHEAP, false);
                const MilliFunds ownRich = evalLawAJF1BaitAndMulti(SESS_AJ_OR, COV_CLOSE_X, false, BAIT_RICH, false);
                const MilliFunds enClose = evalLawAJF1BaitAndMulti(SESS_AJ_EC, COV_CLOSE_X, false, BAIT_CHEAP, true);
                const MilliFunds enBack = evalLawAJF1BaitAndMulti(SESS_AJ_EB, COV_BACK_X, false, BAIT_CHEAP, true);
                const MilliFunds enMulti = evalLawAJF1BaitAndMulti(SESS_AJ_EM, COV_CLOSE_X, true, BAIT_CHEAP, true);
                const MilliFunds enRich = evalLawAJF1BaitAndMulti(SESS_AJ_ER, COV_CLOSE_X, false, BAIT_RICH, true);
                const std::string lajMsg = "v5.15(Law AJ): F1-moved effReadyTurn>=2 + per-shooter F1 bait exclusion holds symmetrically [ownC=" +
                    std::to_string(ownClose) + " ownB=" + std::to_string(ownBack) +
                    " ownM=" + std::to_string(ownMulti) + " ownR=" + std::to_string(ownRich) +
                    " enC=" + std::to_string(enClose) + " enB=" + std::to_string(enBack) +
                    " enM=" + std::to_string(enMulti) + " enR=" + std::to_string(enRich) + "]";
                expect(ownClose == 0 && ownBack < ownClose && ownMulti == -EXP_CLEAN_ONLY && ownRich == -EXP_RICH_F1_NET &&
                       enClose == 0 && enBack > enClose && enMulti == EXP_CLEAN_ONLY && enRich == EXP_RICH_F1_NET, lajMsg.c_str());
            }
            // Law AK (Commit BG, v515-pass2-no-eternal-melee-slot-cap): Unarmed corner blocker limits Turn-1 simultaneous F1 melee slots to 1 without deleting distinct future-turn Pass-2 melee attackers symmetrically.
            {
                static constexpr MilliFunds EXP_P2_BOTH = 8'400'000;
                static constexpr MilliFunds EXP_T1_OPEN = 13'200'000, EXP_T1_BLK = 12'600'000;
                static constexpr std::uint64_t SESS_AK_OP0 = 8140U, SESS_AK_OP1 = 8142U, SESS_AK_OT0 = 8144U, SESS_AK_OT1 = 8146U;
                static constexpr std::uint64_t SESS_AK_EP0 = 8148U, SESS_AK_EP1 = 8150U, SESS_AK_ET0 = 8152U, SESS_AK_ET1 = 8154U;
                const MilliFunds ownP2Open = evalLawAKPass2MeleeSlots(SESS_AK_OP0, false, false, false);
                const MilliFunds ownP2Blk = evalLawAKPass2MeleeSlots(SESS_AK_OP1, true, false, false);
                const MilliFunds ownT1Open = evalLawAKPass2MeleeSlots(SESS_AK_OT0, false, true, false);
                const MilliFunds ownT1Blk = evalLawAKPass2MeleeSlots(SESS_AK_OT1, true, true, false);
                const MilliFunds enP2Open = evalLawAKPass2MeleeSlots(SESS_AK_EP0, false, false, true);
                const MilliFunds enP2Blk = evalLawAKPass2MeleeSlots(SESS_AK_EP1, true, false, true);
                const MilliFunds enT1Open = evalLawAKPass2MeleeSlots(SESS_AK_ET0, false, true, true);
                const MilliFunds enT1Blk = evalLawAKPass2MeleeSlots(SESS_AK_ET1, true, true, true);
                const std::string lakMsg = "v5.15(Law AK): unarmed corner blocker caps Turn-1 F1 slots without deleting multi-turn Pass-2 attackers symmetrically [oP2=" +
                    std::to_string(ownP2Open) + "/" + std::to_string(ownP2Blk) +
                    " oT1=" + std::to_string(ownT1Open) + "/" + std::to_string(ownT1Blk) +
                    " eP2=" + std::to_string(enP2Open) + "/" + std::to_string(enP2Blk) +
                    " eT1=" + std::to_string(enT1Open) + "/" + std::to_string(enT1Blk) + "]";
                expect(ownP2Open == -EXP_P2_BOTH && ownP2Blk == -EXP_P2_BOTH &&
                       ownT1Open == -EXP_T1_OPEN && ownT1Blk == -EXP_T1_BLK &&
                       enP2Open == EXP_P2_BOTH && enP2Blk == EXP_P2_BOTH &&
                       enT1Open == EXP_T1_OPEN && enT1Blk == EXP_T1_BLK, lakMsg.c_str());
            }
            // Law AL (Commit BI, v515-gate-min-breach-turns-to-f1): Sealed Turn-0 friendly box delays immediate ft==1 melee without granting phantom delay against distant ft>=2 Pass-2 attackers symmetrically.
            {
                static constexpr MilliFunds EXP_T1_OPEN_AL = 13'500'000, EXP_DELAYED_T2_AL = 12'000'000;
                static constexpr std::uint64_t SESS_AL_OP0 = 8160U, SESS_AL_OP1 = 8162U, SESS_AL_OT0 = 8164U, SESS_AL_OT1 = 8166U;
                static constexpr std::uint64_t SESS_AL_EP0 = 8168U, SESS_AL_EP1 = 8170U, SESS_AL_ET0 = 8172U, SESS_AL_ET1 = 8174U;
                const MilliFunds ownP2Open = evalLawALMinBreachTurnsF1Gate(SESS_AL_OP0, false, false, false);
                const MilliFunds ownP2Seal = evalLawALMinBreachTurnsF1Gate(SESS_AL_OP1, true, false, false);
                const MilliFunds ownT1Open = evalLawALMinBreachTurnsF1Gate(SESS_AL_OT0, false, true, false);
                const MilliFunds ownT1Seal = evalLawALMinBreachTurnsF1Gate(SESS_AL_OT1, true, true, false);
                const MilliFunds enP2Open = evalLawALMinBreachTurnsF1Gate(SESS_AL_EP0, false, false, true);
                const MilliFunds enP2Seal = evalLawALMinBreachTurnsF1Gate(SESS_AL_EP1, true, false, true);
                const MilliFunds enT1Open = evalLawALMinBreachTurnsF1Gate(SESS_AL_ET0, false, true, true);
                const MilliFunds enT1Seal = evalLawALMinBreachTurnsF1Gate(SESS_AL_ET1, true, true, true);
                const std::string lalMsg = "v5.15(Law AL): sealed Turn-0 box delays ft==1 melee without phantom delay on ft>=2 Pass-2 attackers symmetrically [oP2=" +
                    std::to_string(ownP2Open) + "/" + std::to_string(ownP2Seal) +
                    " oT1=" + std::to_string(ownT1Open) + "/" + std::to_string(ownT1Seal) +
                    " eP2=" + std::to_string(enP2Open) + "/" + std::to_string(enP2Seal) +
                    " eT1=" + std::to_string(enT1Open) + "/" + std::to_string(enT1Seal) + "]";
                expect(ownP2Open == -EXP_DELAYED_T2_AL && ownP2Seal == -EXP_DELAYED_T2_AL &&
                       ownT1Open == -EXP_T1_OPEN_AL && ownT1Seal == -EXP_DELAYED_T2_AL &&
                       enP2Open == EXP_DELAYED_T2_AL && enP2Seal == EXP_DELAYED_T2_AL &&
                       enT1Open == EXP_T1_OPEN_AL && enT1Seal == EXP_DELAYED_T2_AL, lalMsg.c_str());
            }
            // Law AN (Commit BJ, v515-terrain-turnstepped-speed-evasion): Terrain-aware turn-stepped speed evasion lets Tires-on-Roads escape Foot and Mech escape Recon onto Mountain, while Foot catches Tires-on-Plains and faster Recon catches Rocket symmetrically.
            {
                static constexpr std::uint64_t SESS_AN_OR = 8180U, SESS_AN_OP = 8182U, SESS_AN_OM = 8184U, SESS_AN_OF = 8186U;
                static constexpr std::uint64_t SESS_AN_ER = 8188U, SESS_AN_EP = 8190U, SESS_AN_EM = 8192U, SESS_AN_EF = 8194U;
                const MilliFunds ownRoad = evalLawANTerrainSpeedEvasion(SESS_AN_OR, LawANMode::TiresOnRoadVsFoot, false);
                const MilliFunds ownPlains = evalLawANTerrainSpeedEvasion(SESS_AN_OP, LawANMode::TiresOnPlainsVsFoot, false);
                const MilliFunds ownMtn = evalLawANTerrainSpeedEvasion(SESS_AN_OM, LawANMode::MechOnMountainVsRecon, false);
                const MilliFunds ownFast = evalLawANTerrainSpeedEvasion(SESS_AN_OF, LawANMode::FasterReconVsRocket, false);
                const MilliFunds enRoad = evalLawANTerrainSpeedEvasion(SESS_AN_ER, LawANMode::TiresOnRoadVsFoot, true);
                const MilliFunds enPlains = evalLawANTerrainSpeedEvasion(SESS_AN_EP, LawANMode::TiresOnPlainsVsFoot, true);
                const MilliFunds enMtn = evalLawANTerrainSpeedEvasion(SESS_AN_EM, LawANMode::MechOnMountainVsRecon, true);
                const MilliFunds enFast = evalLawANTerrainSpeedEvasion(SESS_AN_EF, LawANMode::FasterReconVsRocket, true);
                const std::string lanMsg = "v5.15(Law AN): turn-stepped terrain speed evasion (road/plains/mountain/faster) holds symmetrically [own=" +
                    std::to_string(ownRoad) + "/" + std::to_string(ownPlains) + "/" +
                    std::to_string(ownMtn) + "/" + std::to_string(ownFast) + " en=" +
                    std::to_string(enRoad) + "/" + std::to_string(enPlains) + "/" +
                    std::to_string(enMtn) + "/" + std::to_string(enFast) + "]";
                expect(ownRoad == 0 && ownPlains > 0 && ownMtn == 0 && ownFast > 0 &&
                       enRoad == 0 && enPlains == -ownPlains && enMtn == 0 && enFast == -ownFast, lanMsg.c_str());
            }
            // Law AM (Commit BK, v515-zero-cap-alternating-see-counter-cover): Zero-cap alternating minimax SEE counter-cover flips 1/2/3/4-ply chains symmetrically ($0 -> +8M -> $0 -> +8M).
            {
                static constexpr MilliFunds EXP_SEE_OPEN_AM = 8'000'000;
                static constexpr int PLY_1 = 1, PLY_2 = 2, PLY_3 = 3, PLY_4 = 4;
                static constexpr std::uint64_t SESS_AM_O1 = 8200U, SESS_AM_O2 = 8202U, SESS_AM_O3 = 8204U, SESS_AM_O4 = 8206U;
                static constexpr std::uint64_t SESS_AM_E1 = 8208U, SESS_AM_E2 = 8210U, SESS_AM_E3 = 8212U, SESS_AM_E4 = 8214U;
                const MilliFunds ownP1 = evalLawAMAlternatingSeeChain(SESS_AM_O1, PLY_1, false);
                const MilliFunds ownP2 = evalLawAMAlternatingSeeChain(SESS_AM_O2, PLY_2, false);
                const MilliFunds ownP3 = evalLawAMAlternatingSeeChain(SESS_AM_O3, PLY_3, false);
                const MilliFunds ownP4 = evalLawAMAlternatingSeeChain(SESS_AM_O4, PLY_4, false);
                const MilliFunds enP1 = evalLawAMAlternatingSeeChain(SESS_AM_E1, PLY_1, true);
                const MilliFunds enP2 = evalLawAMAlternatingSeeChain(SESS_AM_E2, PLY_2, true);
                const MilliFunds enP3 = evalLawAMAlternatingSeeChain(SESS_AM_E3, PLY_3, true);
                const MilliFunds enP4 = evalLawAMAlternatingSeeChain(SESS_AM_E4, PLY_4, true);
                const std::string lamMsg = "v5.15(Law AM): zero-cap 1/2/3/4-ply alternating minimax SEE counter-cover holds symmetrically [own=" +
                    std::to_string(ownP1) + "/" + std::to_string(ownP2) + "/" +
                    std::to_string(ownP3) + "/" + std::to_string(ownP4) + " en=" +
                    std::to_string(enP1) + "/" + std::to_string(enP2) + "/" +
                    std::to_string(enP3) + "/" + std::to_string(enP4) + "]";
                expect(ownP1 == 0 && ownP2 == EXP_SEE_OPEN_AM && ownP3 == 0 && ownP4 == EXP_SEE_OPEN_AM &&
                       enP1 == 0 && enP2 == -EXP_SEE_OPEN_AM && enP3 == 0 && enP4 == -EXP_SEE_OPEN_AM, lamMsg.c_str());
            }
            // Law AO (Commit BO, v515-direct-sync-wait-turn): Direct attacker advancing closer synchronizes its strike turn with slower counter-cover wingman instead of losing value to backward-retreat delay symmetrically.
            {
                static constexpr MilliFunds EXP_SYNC_AO = 7'000'000;
                static constexpr std::uint64_t SESS_AO_OF = 8220U, SESS_AO_OB = 8222U;
                static constexpr std::uint64_t SESS_AO_EF = 8224U, SESS_AO_EB = 8226U;
                const UnifiedTeamScore ownFwd = evalLawAODirectSyncWaitTurn(SESS_AO_OF, true, false);
                const UnifiedTeamScore ownBack = evalLawAODirectSyncWaitTurn(SESS_AO_OB, false, false);
                const UnifiedTeamScore enFwd = evalLawAODirectSyncWaitTurn(SESS_AO_EF, true, true);
                const UnifiedTeamScore enBack = evalLawAODirectSyncWaitTurn(SESS_AO_EB, false, true);
                const std::string laoMsg = "v5.15(Law AO): direct attacker synchronizes strike turn with slower wingman without backward-delay inversion symmetrically [own=" +
                    std::to_string(ownFwd.forwardCoverage) + "/" + std::to_string(ownBack.forwardCoverage) +
                    " geo=" + std::to_string(ownFwd.geodesicProgress) + "/" + std::to_string(ownBack.geodesicProgress) +
                    " en=" + std::to_string(enFwd.forwardCoverage) + "/" + std::to_string(enBack.forwardCoverage) + "]";
                expect(ownFwd.forwardCoverage == EXP_SYNC_AO && ownBack.forwardCoverage == EXP_SYNC_AO &&
                       ownFwd.geodesicProgress > ownBack.geodesicProgress &&
                       enFwd.forwardCoverage == -EXP_SYNC_AO && enBack.forwardCoverage == -EXP_SYNC_AO, laoMsg.c_str());
            }
            // Law AP (Commit BP, v515-see-safe-responder-and-fallback): Safe indirect (risk=0) and Ply-2 fallback prevent a suicidal teammate from blocking a safer responder symmetrically.
            {
                static constexpr MilliFunds EXP_SEE_AP = 8'000'000;
                static constexpr std::uint64_t SESS_AP_O1 = 8240U, SESS_AP_O2 = 8242U, SESS_AP_O3 = 8244U;
                static constexpr std::uint64_t SESS_AP_E1 = 8246U, SESS_AP_E2 = 8248U, SESS_AP_E3 = 8250U;
                const MilliFunds ownInd = evalLawAPSeeSafeResponderAndFallback(SESS_AP_O1, LawAPMode::SafeIndirectOnly, false);
                const MilliFunds ownIndFlak = evalLawAPSeeSafeResponderAndFallback(SESS_AP_O2, LawAPMode::SafeIndirectPlusSuicidalDirect, false);
                const MilliFunds ownTankFlak = evalLawAPSeeSafeResponderAndFallback(SESS_AP_O3, LawAPMode::ResilientDirectPlusSuicidalDirect, false);
                const MilliFunds enInd = evalLawAPSeeSafeResponderAndFallback(SESS_AP_E1, LawAPMode::SafeIndirectOnly, true);
                const MilliFunds enIndFlak = evalLawAPSeeSafeResponderAndFallback(SESS_AP_E2, LawAPMode::SafeIndirectPlusSuicidalDirect, true);
                const MilliFunds enTankFlak = evalLawAPSeeSafeResponderAndFallback(SESS_AP_E3, LawAPMode::ResilientDirectPlusSuicidalDirect, true);
                const std::string lapMsg = "v5.15(Law AP): safe indirect (risk=0) and Ply-2 fallback prevent suicidal teammate from blocking counter-cover symmetrically [own=" +
                    std::to_string(ownInd) + "/" + std::to_string(ownIndFlak) + "/" + std::to_string(ownTankFlak) +
                    " en=" + std::to_string(enInd) + "/" + std::to_string(enIndFlak) + "/" + std::to_string(enTankFlak) + "]";
                expect(ownInd == EXP_SEE_AP && ownIndFlak == EXP_SEE_AP && ownTankFlak == EXP_SEE_AP &&
                       enInd == -EXP_SEE_AP && enIndFlak == -EXP_SEE_AP && enTankFlak == -EXP_SEE_AP, lapMsg.c_str());
            }
            // Law AQ (Commit BT, v515-gate-defoccgen-to-f1): Turn-0 defender occupancy only blocks immediate ft==1, never multi-turn ft>=2 indirect ring, direct adj, or speed evasion symmetrically.
            {
                static constexpr std::uint64_t SESS_AQ_OI0 = 8260U, SESS_AQ_OI1 = 8262U, SESS_AQ_OD0 = 8264U, SESS_AQ_OD1 = 8266U;
                static constexpr std::uint64_t SESS_AQ_OE0 = 8268U, SESS_AQ_OE1 = 8270U;
                static constexpr std::uint64_t SESS_AQ_EI0 = 8272U, SESS_AQ_EI1 = 8274U, SESS_AQ_ED0 = 8276U, SESS_AQ_ED1 = 8278U;
                static constexpr std::uint64_t SESS_AQ_EE0 = 8280U, SESS_AQ_EE1 = 8282U;
                const MilliFunds ownInd0 = evalLawAQDefOccGatePass2(SESS_AQ_OI0, LawAQMode::IndirectRingPass2, false, false);
                const MilliFunds ownInd1 = evalLawAQDefOccGatePass2(SESS_AQ_OI1, LawAQMode::IndirectRingPass2, true, false);
                const MilliFunds ownDir0 = evalLawAQDefOccGatePass2(SESS_AQ_OD0, LawAQMode::DirectAdjPass2, false, false);
                const MilliFunds ownDir1 = evalLawAQDefOccGatePass2(SESS_AQ_OD1, LawAQMode::DirectAdjPass2, true, false);
                const MilliFunds ownEv0 = evalLawAQDefOccGatePass2(SESS_AQ_OE0, LawAQMode::SpeedEvadePass2, false, false);
                const MilliFunds ownEv1 = evalLawAQDefOccGatePass2(SESS_AQ_OE1, LawAQMode::SpeedEvadePass2, true, false);
                const MilliFunds enInd0 = evalLawAQDefOccGatePass2(SESS_AQ_EI0, LawAQMode::IndirectRingPass2, false, true);
                const MilliFunds enInd1 = evalLawAQDefOccGatePass2(SESS_AQ_EI1, LawAQMode::IndirectRingPass2, true, true);
                const MilliFunds enDir0 = evalLawAQDefOccGatePass2(SESS_AQ_ED0, LawAQMode::DirectAdjPass2, false, true);
                const MilliFunds enDir1 = evalLawAQDefOccGatePass2(SESS_AQ_ED1, LawAQMode::DirectAdjPass2, true, true);
                const MilliFunds enEv0 = evalLawAQDefOccGatePass2(SESS_AQ_EE0, LawAQMode::SpeedEvadePass2, false, true);
                const MilliFunds enEv1 = evalLawAQDefOccGatePass2(SESS_AQ_EE1, LawAQMode::SpeedEvadePass2, true, true);
                const std::string laqMsg = "v5.15(Law AQ): Turn-0 defOccGen is gated strictly to ft==1 across indirect ring, direct adj, and speed evasion symmetrically [ownInd=" +
                    std::to_string(ownInd0) + "/" + std::to_string(ownInd1) +
                    " ownDir=" + std::to_string(ownDir0) + "/" + std::to_string(ownDir1) +
                    " ownEv=" + std::to_string(ownEv0) + "/" + std::to_string(ownEv1) +
                    " enInd=" + std::to_string(enInd0) + "/" + std::to_string(enInd1) +
                    " enDir=" + std::to_string(enDir0) + "/" + std::to_string(enDir1) +
                    " enEv=" + std::to_string(enEv0) + "/" + std::to_string(enEv1) + "]";
                expect(ownInd0 > 0 && ownInd1 == ownInd0 &&
                       ownDir0 > 0 && ownDir1 == ownDir0 &&
                       ownEv0 == 0 && ownEv1 == 0 &&
                       enInd0 == -ownInd0 && enInd1 == enInd0 &&
                       enDir0 == -ownDir0 && enDir1 == enDir0 &&
                       enEv0 == 0 && enEv1 == 0, laqMsg.c_str());
            }
            // Law AR (Commit BU, v515-see-risk-scaling-and-ply3-wave): Horizon-scaled SEE risk and non-blocking responder ranking prevent cheap Infantry chippers from shadowing lethal heavy responders symmetrically.
            {
                static constexpr std::uint64_t SESS_AR_O0 = 8290U, SESS_AR_O1 = 8292U;
                static constexpr std::uint64_t SESS_AR_E0 = 8294U, SESS_AR_E1 = 8296U;
                const MilliFunds ownNoInf = evalLawARSeeRiskScalingAndNoInfShadow(SESS_AR_O0, false, false);
                const MilliFunds ownWithInf = evalLawARSeeRiskScalingAndNoInfShadow(SESS_AR_O1, true, false);
                const MilliFunds enNoInf = evalLawARSeeRiskScalingAndNoInfShadow(SESS_AR_E0, false, true);
                const MilliFunds enWithInf = evalLawARSeeRiskScalingAndNoInfShadow(SESS_AR_E1, true, true);
                const std::string larMsg = "v5.15(Law AR): horizon-scaled SEE risk prevents cheap chipper from shadowing strong Ply-4 responder symmetrically [own=" +
                    std::to_string(ownNoInf) + "/" + std::to_string(ownWithInf) +
                    " en=" + std::to_string(enNoInf) + "/" + std::to_string(enWithInf) + "]";
                expect(ownNoInf > 0 && ownWithInf == ownNoInf &&
                       enNoInf == -ownNoInf && enWithInf == enNoInf, larMsg.c_str());
            }
            // Law AS (Commit BU, v515-see-risk-scaling-and-ply3-wave): Ply-3 multi-defender focus-fire wave crushes heavy Ply-2 dives without locking combining defenders out of their independent offensive arcs symmetrically.
            {
                static constexpr std::uint64_t SESS_AS_OS = 8300U, SESS_AS_OD = 8302U, SESS_AS_OI = 8304U;
                static constexpr std::uint64_t SESS_AS_ES = 8306U, SESS_AS_ED = 8308U, SESS_AS_EI = 8310U;
                const MilliFunds ownSingle = evalLawASPly3WaveAndNonLocking(SESS_AS_OS, LawASMode::SingleDefender, false);
                const MilliFunds ownDual = evalLawASPly3WaveAndNonLocking(SESS_AS_OD, LawASMode::DualWave, false);
                const MilliFunds ownIndep = evalLawASPly3WaveAndNonLocking(SESS_AS_OI, LawASMode::DualWaveWithIndependentTargets, false);
                const MilliFunds enSingle = evalLawASPly3WaveAndNonLocking(SESS_AS_ES, LawASMode::SingleDefender, true);
                const MilliFunds enDual = evalLawASPly3WaveAndNonLocking(SESS_AS_ED, LawASMode::DualWave, true);
                const MilliFunds enIndep = evalLawASPly3WaveAndNonLocking(SESS_AS_EI, LawASMode::DualWaveWithIndependentTargets, true);
                const std::string lasMsg = "v5.15(Law AS): Ply-3 multi-defender wave crushes heavy Ply-2 dive without locking combining defenders from independent offense symmetrically [own=" +
                    std::to_string(ownSingle) + "/" + std::to_string(ownDual) + "/" + std::to_string(ownIndep) +
                    " en=" + std::to_string(enSingle) + "/" + std::to_string(enDual) + "/" + std::to_string(enIndep) + "]";
                expect(ownSingle > 0 && ownDual < ownSingle && ownIndep < ownDual &&
                       enSingle == -ownSingle && enDual == -ownDual && enIndep == -ownIndep, lasMsg.c_str());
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
        testV514Commit5AF1AndSymmetry(expect); testV514Commit5BParityAndBreach(expect);
        testV514Commit5CBoundsAndDirtyParity(expect); testV514Commit5DCaptureCompletionDominance(expect);
        testV514Commit5EConservationAndMirror(expect);
        testV514Commit5FLatencyAndAdmissibility(expect);
        testV514StructuralLawSuite(expect);
        testV515Cap1aTransportLaws(expect);
        testV515Cap1bStockVictoryLaws(expect);
        testV515ForwardAndChokeLaws(expect);
        testV515CommitAkmLaws(expect);
    }
} // namespace V511RegressionTests
