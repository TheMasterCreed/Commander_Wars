#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O0,no-var-tracking,no-var-tracking-assignments")
#endif
#include "tests/coordinator_ai/v422regression_common.h"

namespace V422RegressionTests
{
    void runShard03(ExpectFn expect)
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

        // 5. Multi-front alternateFrontAnchorsFor + exposed alternate-front shortlist (Day 7 #36, Day 12 #80).
        {
            constexpr int MF_W = 10;
            constexpr int MF_H = 16;
            constexpr int SESS_MF = 9422;
            constexpr int ID_TANK = 42201;
            constexpr int ID_ENORTH = 42202;
            constexpr int ID_ESOUTH = 42203;
            constexpr TilePoint TANK_ORIG{2, 8};
            constexpr TilePoint NORTH_ENEMY{2, 3};
            constexpr TilePoint SOUTH_ENEMY{2, 14};
            constexpr TilePoint SOUTH_STEP{2, 12};
            constexpr TilePoint NORTH_STEP{2, 7};
            constexpr MilliFunds EXPOSED_NORTH = -6'000'000;
            constexpr MilliFunds EXPOSED_SOUTH = -3'500'000;

            MobilityCostGrid g(MF_W, MF_H);
            for (int y = 0; y < MF_H; ++y)
                for (int x = 0; x < MF_W; ++x)
                    g.setTileCost(x, y, 1);
            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & loc = *locPtr;
            loc.width = MF_W;
            loc.height = MF_H;
            loc.grids.push_back(g);
            loc.units = {
                makePawn(ID_TANK, TANK_ORIG, TANK_MOVE, TANK_COST, false),
                makePawn(ID_ENORTH, NORTH_ENEMY, TANK_MOVE, TANK_COST, true),
                makePawn(ID_ESOUTH, SOUTH_ENEMY, CAP_MOVE, INF_COST, true),
            };
            loc.weapon = [](int att, int def, int dist) -> double {
                if (dist != 1) return 0.0;
                if (att == 0 && def == 1) return TANK_VS_TANK;
                if (att == 0 && def == 2) return TANK_VS_INF;
                if (att == 1 && def == 0) return TANK_VS_TANK;
                if (att == 2 && def == 0) return INF_VS_TANK;
                return 0.0;
            };
            const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(MF_W, MF_H, {
                makeKnownUnit(TANK_ORIG, 0, TANK_MOVE, 1, 1, true, true),
                makeKnownUnit(NORTH_ENEMY, 1, TANK_MOVE, 1, 1, true, true),
                makeKnownUnit(SOUTH_ENEMY, 1, CAP_MOVE, 1, 1, true, true),
            });
            std::vector<CandidateBundle> cands{
                makePosBundle(0, TANK_ORIG, TANK_ORIG, TANK_COST, FULL_HP),
                makePosBundle(0, TANK_ORIG, NORTH_STEP, TANK_COST, FULL_HP, EXPOSED_NORTH, {1}),
                makePosBundle(0, TANK_ORIG, SOUTH_STEP, TANK_COST, FULL_HP, EXPOSED_SOUTH, {2}),
            };
            AssignmentInput in;
            in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            in.unitLinks = {{ID_TANK, TANK_ORIG}, {ID_ENORTH, NORTH_ENEMY}, {ID_ESOUTH, SOUTH_ENEMY}};
            in.actors = {{0, ID_TANK, cands}};
            TurnPlan tp;
            const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_TANK, cands[0]));
            tp.claimDestination(a0, TANK_ORIG);
            const std::vector<MasterActorSelection> mfSel{{ID_TANK, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
            const auto mfOrd = tp.executionOrder().order;
            const auto built = buildMasterAssignmentProblem(in, {
                .sessionIdentity = SESS_MF,
                .selections = mfSel,
                .pIncumbentPlan = &tp,
                .incumbentExecutionOrder = mfOrd,
            });
            PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                .width = MF_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
            });
            const ReplyBoard board{.width = MF_W, .height = MF_H, .combat = locPtr};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            loc.workLeft = &work;
            UnifiedTeamEvaluator eval(*built.problem, know, field, {}, loc, board, 1, work, dummyHq, dummySlots);
            const auto altAnchors = eval.alternateFrontAnchorsFor(0);
            const bool hasAltFront = !altAnchors.empty() &&
                (std::ranges::find(altAnchors, SOUTH_ENEMY) != altAnchors.end() ||
                 std::ranges::find(altAnchors, NORTH_ENEMY) != altAnchors.end());
            expect(hasAltFront,
                   "v4.22 multi-front routing test: Tank retains distinct secondary front anchor in alternateFrontAnchorsFor");
        }

        // 6. Low-exposure staging slots (Day 15 Tank #88): low-exposure forward tile beats deep suicide tiles and avoids 5-tile retreat.
        {
            constexpr int ST_W = 14;
            constexpr int ST_H = 10;
            constexpr int SESS_ST = 9423;
            constexpr int ID_TANK = 42301;
            constexpr int ID_E1 = 42302;
            constexpr int ID_E2 = 42303;
            constexpr int ID_E3 = 42304;
            constexpr int ID_ALLY = 42305;
            constexpr int DEEP_BASE_X = 9;
            constexpr int DEEP_BASE_Y = 5;
            constexpr int DEEP_COLS = 4;
            constexpr int KI_E3 = 3;
            constexpr int KI_ALLY = 4;
            constexpr TilePoint TANK_ORIG{8, 7};
            constexpr TilePoint RETREAT_TILE{2, 7};
            constexpr TilePoint STAGE_TILE{8, 6};
            constexpr TilePoint ALLY_POS{7, 6};
            constexpr TilePoint E1_POS{10, 4};
            // Keep E2/E3 Tanks within 1-turn strike range of deep tiles (9..12,4..5) but > TANK_MOVE from STAGE_TILE (8,6).
            constexpr TilePoint E2_POS{12, 2};
            constexpr TilePoint E3_POS{13, 2};
            constexpr int SUICIDE_COUNT = 8;
            constexpr MilliFunds SUICIDE_EXP = -7'000'000;
            constexpr MilliFunds STAGE_EXP = -1'000'000;

            MobilityCostGrid g(ST_W, ST_H);
            for (int y = 0; y < ST_H; ++y)
                for (int x = 0; x < ST_W; ++x)
                    g.setTileCost(x, y, 1);
            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & loc = *locPtr;
            loc.width = ST_W;
            loc.height = ST_H;
            loc.grids.push_back(g);
            loc.units = {
                makePawn(ID_TANK, TANK_ORIG, TANK_MOVE, TANK_COST, false),
                makePawn(ID_E1, E1_POS, CAP_MOVE, INF_COST, true),
                makePawn(ID_E2, E2_POS, TANK_MOVE, TANK_COST, true),
                makePawn(ID_E3, E3_POS, TANK_MOVE, TANK_COST, true),
                makePawn(ID_ALLY, ALLY_POS, TANK_MOVE, TANK_COST, false),
            };
            loc.weapon = [](int att, int def, int dist) -> double {
                if (dist != 1) return 0.0;
                const bool attFriendly = (att == 0 || att == KI_ALLY);
                const bool defFriendly = (def == 0 || def == KI_ALLY);
                if (attFriendly && def == 1) return TANK_VS_INF;
                if (attFriendly && (def == 2 || def == KI_E3)) return TANK_VS_TANK;
                if (att == 1 && defFriendly) return INF_VS_TANK;
                if ((att == 2 || att == KI_E3) && defFriendly) return TANK_VS_TANK;
                return 0.0;
            };
            const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(ST_W, ST_H, {
                makeKnownUnit(TANK_ORIG, 0, TANK_MOVE, 1, 1, true, true),
                makeKnownUnit(E1_POS, 1, CAP_MOVE, 1, 1, true, true),
                makeKnownUnit(E2_POS, 1, TANK_MOVE, 1, 1, true, true),
                makeKnownUnit(E3_POS, 1, TANK_MOVE, 1, 1, true, true),
                makeKnownUnit(ALLY_POS, 0, TANK_MOVE, 1, 1, true, true),
            });
            const auto makeRealExposedBundle = [&](TilePoint dst, MilliFunds exp, std::initializer_list<int> shList) {
                CandidateBundle b = makePosBundle(0, TANK_ORIG, dst, TANK_COST, FULL_HP, exp, shList);
                auto tf = std::make_shared<ReplyTileFacts>(*b.replyFacts->tile);
                auto rf = std::make_shared<ReplyFacts>(*b.replyFacts);
                rf->tile = tf;
                static constexpr std::array ORTHO{TilePoint{1, 0}, TilePoint{-1, 0}, TilePoint{0, 1}, TilePoint{0, -1}};
                for (std::size_t si = 0; si < tf->shooters.size(); ++si)
                {
                    auto & sh = tf->shooters[si];
                    const int sKi = sh.shooterIndex;
                    sh.slot = sKi;
                    sh.tile = loc.units[static_cast<std::size_t>(sKi)].tile;
                    sh.dayStartHpSteps = UNIT_HP_STEPS;
                    sh.distance = 1;
                    sh.cost = loc.units[static_cast<std::size_t>(sKi)].replacementCost;
                    for (const TilePoint d : ORTHO)
                    {
                        const TilePoint ft{dst.x + d.x, dst.y + d.y};
                        if (ft.x >= 0 && ft.y >= 0 && ft.x < ST_W && ft.y < ST_H)
                            sh.firingTiles.push_back(ft);
                    }
                    const double dmg = loc.weapon(sKi, 0, 1);
                    const double ctr = loc.weapon(0, sKi, 1);
                    rf->shots[si] = ReplyShotBase{.rawBase = dmg, .withAmmo = dmg, .counterRawBase = ctr};
                }
                b.replyFacts = rf;
                return b;
            };
            std::vector<CandidateBundle> cands;
            cands.push_back(makePosBundle(0, TANK_ORIG, RETREAT_TILE, TANK_COST, FULL_HP, 0, {}));
            // 8 closer deep-exposed tiles with real E0 enemy tank + infantry fire that STAGE_TILE must beat.
            for (int i = 0; i < SUICIDE_COUNT; ++i)
            {
                const TilePoint deep{DEEP_BASE_X + (i % DEEP_COLS), DEEP_BASE_Y - (i / DEEP_COLS)};
                cands.push_back(makeRealExposedBundle(deep, SUICIDE_EXP, {1, 2, KI_E3}));
            }
            const int stageOpt = static_cast<int>(cands.size());
            cands.push_back(makeRealExposedBundle(STAGE_TILE, STAGE_EXP, {1}));

            AssignmentInput in;
            in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            in.unitLinks = {{ID_TANK, TANK_ORIG}, {ID_E1, E1_POS}, {ID_E2, E2_POS}, {ID_E3, E3_POS}, {ID_ALLY, ALLY_POS}};
            in.actors = {{0, ID_TANK, cands}};
            TurnPlan tp;
            const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_TANK, cands[0]));
            tp.claimDestination(a0, RETREAT_TILE);
            const std::vector<MasterActorSelection> stSel{{ID_TANK, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
            const auto stOrd = tp.executionOrder().order;
            const auto built = buildMasterAssignmentProblem(in, {
                .sessionIdentity = SESS_ST,
                .selections = stSel,
                .pIncumbentPlan = &tp,
                .incumbentExecutionOrder = stOrd,
            });
            PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                .width = ST_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
            });
            const ReplyBoard board{.width = ST_W, .height = ST_H, .combat = locPtr};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            loc.workLeft = &work;
            const std::vector<int> start{0};
            const std::vector<int> emptyFixed;
            const auto res = optimizeUnifiedTeam(
                *built.problem, know, field, {}, loc, board, start, emptyFixed, 1, work, dummyHq, dummySlots, allowAll);
            expect(res.bestScore.valid && res.bestTeam.size() == 1 && res.bestTeam[0] == stageOpt,
                   "v4.22 Day 15 staging-slot test: Tank retains low-exposure forward tile (8,6) behind 8 deep suicide tiles instead of retreating to (2,7)");
        }

        // 7. Indirect blind-spot melee-square cover + F0-killed enemy exclusion + vacate/F1 deterrence coupling (Day 9 Artillery).
        {
            constexpr int ART_W = 12;
            constexpr int ART_H = 12;
            constexpr int SESS_ART = 9424;
            constexpr int ID_ARTY = 42401;
            constexpr int ID_KILLER = 42402;
            constexpr int ID_EDEAD = 42403;
            constexpr int ID_ELIVE = 42404;
            constexpr int KI_ELIVE = 3;
            constexpr TilePoint ARTY_POST{7, 6};
            constexpr TilePoint ARTY_FAR{5, 6};
            constexpr TilePoint ARTY_CLEAR{6, 6};
            constexpr TilePoint DEFENDED{8, 6};
            constexpr TilePoint DEFENDED_EAST{9, 6};
            constexpr TilePoint KILLER_ORIG{4, 6};
            constexpr TilePoint KILLER_FIRE_SQ{6, 5};
            constexpr TilePoint DEAD_ENEMY{7, 5};
            constexpr TilePoint LIVE_ENEMY{10, 6};

            MobilityCostGrid g(ART_W, ART_H);
            for (int y = 0; y < ART_H; ++y)
                for (int x = 0; x < ART_W; ++x)
                    g.setTileCost(x, y, 1);
            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & loc = *locPtr;
            loc.width = ART_W;
            loc.height = ART_H;
            loc.grids.push_back(g);
            loc.units = {
                makePawn(ID_ARTY, ARTY_POST, ARTY_MOVE, ARTY_COST, false),
                makePawn(ID_KILLER, KILLER_ORIG, TANK_MOVE, TANK_COST, false),
                makePawn(ID_EDEAD, DEAD_ENEMY, TANK_MOVE, TANK_COST, true),
                makePawn(ID_ELIVE, LIVE_ENEMY, TANK_MOVE, TANK_COST, true),
            };
            loc.weapon = [](int att, int def, int dist) -> double {
                if (att == 0 && (def == 2 || def == KI_ELIVE) && dist >= ARTY_MIN_R && dist <= ARTY_MAX_R) return ARTY_VS_TANK;
                if (att == 1 && (def == 2 || def == KI_ELIVE) && dist == 1) return LETHAL_DMG;
                if ((att == 2 || att == KI_ELIVE) && (def == 0 || def == 1) && dist == 1) return TANK_VS_ARTY;
                return 0.0;
            };
            const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(ART_W, ART_H, {
                makeKnownUnit(ARTY_POST, 0, ARTY_MOVE, ARTY_MIN_R, ARTY_MAX_R, true, false),
                makeKnownUnit(KILLER_ORIG, 0, TANK_MOVE, 1, 1, true, true),
                makeKnownUnit(DEAD_ENEMY, 1, TANK_MOVE, 1, 1, true, true),
                makeKnownUnit(LIVE_ENEMY, 1, TANK_MOVE, 1, 1, true, true),
            });
            CandidateBundle killerWait = makePosBundle(1, KILLER_ORIG, KILLER_ORIG, TANK_COST, FULL_HP);
            CandidateBundle killerFire = makePosBundle(1, KILLER_ORIG, KILLER_FIRE_SQ, TANK_COST, FULL_HP);
            FireFacts ff;
            ff.targetUnitId = 2;
            ff.targetReplacementCost = TANK_COST;
            ff.targetHpSteps = UNIT_HP_STEPS;
            ff.targetRealHp = FULL_HP;
            ff.damageSteps = UNIT_HP_STEPS;
            ff.isolated = OwnFireReport{.damage = LETHAL_DMG, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
            killerFire.bundle.components.push_back(fireComponent(ff));

            std::vector<CandidateBundle> artyCands{makePosBundle(0, ARTY_POST, ARTY_POST, ARTY_COST, FULL_HP)};
            std::vector<CandidateBundle> killerCands{killerWait, killerFire};
            AssignmentInput in;
            in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            in.unitLinks = {{ID_ARTY, ARTY_POST}, {ID_KILLER, KILLER_ORIG}, {ID_EDEAD, DEAD_ENEMY}, {ID_ELIVE, LIVE_ENEMY}};
            in.actors = {{0, ID_ARTY, artyCands}, {1, ID_KILLER, killerCands}};
            TurnPlan tp;
            const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_ARTY, artyCands[0]));
            tp.claimDestination(a0, ARTY_POST);
            const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_KILLER, killerCands[0]));
            tp.claimDestination(a1, KILLER_ORIG);
            const std::vector<MasterActorSelection> artSel{
                {ID_ARTY, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {ID_KILLER, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
            };
            const auto artOrd = tp.executionOrder().order;
            const auto built = buildMasterAssignmentProblem(in, {
                .sessionIdentity = SESS_ART,
                .selections = artSel,
                .pIncumbentPlan = &tp,
                .incumbentExecutionOrder = artOrd,
            });
            PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                .width = ART_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
            });
            const ReplyBoard board{.width = ART_W, .height = ART_H, .combat = locPtr};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            loc.workLeft = &work;
            UnifiedTeamEvaluator eval(*built.problem, know, field, {}, loc, board, 1, work, dummyHq, dummySlots);

            std::uint8_t eastNorthSouthMask = 0;
            std::uint8_t eastOnlyMask = 0;
            for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
            {
                const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                const TilePoint adj{DEFENDED.x + step.dx, DEFENDED.y + step.dy};
                if (adj != ARTY_POST)
                    eastNorthSouthMask |= static_cast<std::uint8_t>(1u << dirIdx);
                if (adj == DEFENDED_EAST)
                    eastOnlyMask |= static_cast<std::uint8_t>(1u << dirIdx);
            }
            expect(eval.indirectCoversMeleeSquares(0, ARTY_POST, 0, ARTY_MIN_R, ARTY_MAX_R, DEFENDED, eastNorthSouthMask, 0),
                   "v4.22 Day 9 Arty cover test: Artillery at (7,6) covers all melee firing squares around (8,6)");
            expect(!eval.indirectCoversMeleeSquares(0, ARTY_FAR, 0, ARTY_MIN_R, ARTY_MAX_R, DEFENDED, eastOnlyMask, 0),
                   "v4.22 Day 9 Arty cover test: Artillery at (5,6) does not false-positive cover east melee square (9,6) at dist 4");

            const std::array<int, 2> waitChoices{0, 0};
            const std::array<int, 2> killChoices{0, 1};
            const auto liveAfterWait = eval.liveEnemyPositionsFor(0, waitChoices);
            const auto liveAfterKill = eval.liveEnemyPositionsFor(0, killChoices);
            expect(liveAfterWait.size() == 2 && liveAfterKill.size() == 1 && liveAfterKill[0] == LIVE_ENEMY,
                   "v4.22 Day 9 Arty F0-kill test: liveEnemyPositionsFor excludes F0-killed enemy");
            expect(eval.isJammedInReachableBlindSpot(0, ARTY_POST, ARTY_MIN_R, waitChoices) &&
                       !eval.isJammedInReachableBlindSpot(0, ARTY_CLEAR, ARTY_MIN_R, killChoices),
                   "v4.22 Day 9 Arty F0-kill test: F0-killed adjacent enemy stops jamming Artillery blind spot");
        }

        // 8. Max Strike! Day 2 Medium Tank #59: continuous computeRepairValue + leCanEvade on firedInE0 enemies.
        {
            constexpr int MS_W = 10;
            constexpr int MS_H = 6;
            constexpr int SESS_MS = 9425;
            constexpr int MD_MOVE = 5;
            constexpr int KI_EMD = 3;
            constexpr int ACTOR_COUNT_THREE = 3;
            constexpr int ID_FMD = 42501;
            constexpr int ID_FMECH = 42502;
            constexpr int ID_FINF = 42503;
            constexpr int ID_EMD = 42504;
            constexpr TilePoint FAC_TILE{0, 0};
            constexpr TilePoint CITY_TILE{5, 0};
            constexpr TilePoint FMD_ORIG{7, 0};
            constexpr TilePoint FMD_SAFE{4, 2};
            constexpr TilePoint FMECH_ORIG{1, 0};
            constexpr TilePoint FINF_ORIG{1, 1};
            constexpr TilePoint EMD_POS{7, 1};
            constexpr double FMD_START_HP = 4.6;
            constexpr double EMD_START_HP = 8.2;
            constexpr double FMD_AFTER_WAIT_HP = 0.1;
            constexpr double MD_VS_MD_BASE = 55.0;
            constexpr double MECH_VS_MD_BASE = 55.0;
            constexpr double MD_VS_INF_BASE = 95.0;
            constexpr double WAIT_HIT_PCT = 45.0;
            constexpr double FIRE_DMG_PCT = 20.0;
            constexpr double FIRE_COUNTER_PCT = 48.0;
            constexpr MilliFunds WAIT_EXPOSURE = -7'200'000;
            constexpr MilliFunds MAX_DIFF_01_00 = 50'000;
            constexpr int FOREST_STARS = 2;

            MobilityCostGrid g(MS_W, MS_H);
            for (int y = 0; y < MS_H; ++y)
                for (int x = 0; x < MS_W; ++x)
                    g.setTileCost(x, y, 1);
            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & loc = *locPtr;
            loc.width = MS_W;
            loc.height = MS_H;
            loc.grids.push_back(g);
            loc.defense = [FMD_ORIG](int, TilePoint t) -> TerrainDefenseRule {
                if (t == FMD_ORIG) return TerrainDefenseRule{.stars = FOREST_STARS};
                return TerrainDefenseRule{.stars = 0};
            };
            loc.units = {
                makePawn(ID_FMD, FMD_ORIG, MD_MOVE, MD_COST, false, FMD_START_HP),
                makePawn(ID_FMECH, FMECH_ORIG, MECH_MOVE, MECH_COST, false, FULL_HP),
                makePawn(ID_FINF, FINF_ORIG, CAP_MOVE, INF_COST, false, FULL_HP),
                makePawn(ID_EMD, EMD_POS, MD_MOVE, MD_COST, true, EMD_START_HP),
            };
            loc.weapon = [](int att, int def, int dist) -> double {
                if (dist != 1) return 0.0;
                if (att == 0 && def == KI_EMD) return MD_VS_MD_BASE;
                if (att == 1 && def == KI_EMD) return MECH_VS_MD_BASE;
                if (att == 2 && def == KI_EMD) return 1.0;
                if (att == KI_EMD && def == 0) return MD_VS_MD_BASE;
                if (att == KI_EMD && (def == 1 || def == 2)) return MD_VS_INF_BASE;
                return 0.0;
            };
            loc.ownFire = [](int att, TilePoint, int def, double, double, std::array<int, 2>) -> OwnFireReport {
                if (att == 0 && def == KI_EMD)
                    return OwnFireReport{.damage = FIRE_DMG_PCT, .counter = FIRE_COUNTER_PCT, .weapon = 0, .counterWeapon = 0};
                return OwnFireReport{};
            };
            const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(MS_W, MS_H, {
                makeKnownUnit(FMD_ORIG, 0, MD_MOVE, 1, 1, true, true, ceilHpSteps(FMD_START_HP)),
                makeKnownUnit(FMECH_ORIG, 0, MECH_MOVE, 1, 1, true, true),
                makeKnownUnit(FINF_ORIG, 0, CAP_MOVE, 1, 1, true, true),
                makeKnownUnit(EMD_POS, 1, MD_MOVE, 1, 1, true, true, ceilHpSteps(EMD_START_HP)),
            });

            // Candidate 0: WAIT @(7,0) (enemy #35 shoots #59 from 4.6 -> 0.1 HP).
            CandidateBundle candWait = makePosBundle(0, FMD_ORIG, FMD_ORIG, MD_COST, FMD_START_HP, WAIT_EXPOSURE);
            {
                auto tf = std::make_shared<ReplyTileFacts>();
                tf->target = FMD_ORIG;
                ReplyShooterFacts sh;
                sh.slot = 0;
                sh.shooterIndex = KI_EMD;
                sh.tile = EMD_POS;
                sh.dayStartHpSteps = ceilHpSteps(EMD_START_HP);
                sh.distance = 1;
                sh.live = true;
                sh.direct = true;
                sh.firingTiles = {EMD_POS};
                sh.cost = MD_COST;
                tf->shooters = {sh};
                auto rf = std::make_shared<ReplyFacts>();
                rf->tile = tf;
                rf->actorRealHp = FMD_START_HP;
                rf->shots = {ReplyShotBase{.rawBase = MD_VS_MD_BASE, .withAmmo = MD_VS_MD_BASE, .counterRawBase = MD_VS_MD_BASE}};
                candWait.replyFacts = rf;
            }
            // Candidate 1: FIRE @(7,0)->(7,1) (#59 deals 2.0 HP, counter kills #59 to 0.0 HP).
            CandidateBundle candFire = makePosBundle(0, FMD_ORIG, FMD_ORIG, MD_COST, FMD_START_HP);
            {
                FireFacts ff;
                ff.targetUnitId = KI_EMD;
                ff.targetReplacementCost = MD_COST;
                ff.targetHpSteps = ceilHpSteps(EMD_START_HP);
                ff.targetRealHp = EMD_START_HP;
                ff.damageSteps = 2;
                ff.counterSteps = ceilHpSteps(FMD_START_HP);
                ff.isolated = OwnFireReport{.damage = FIRE_DMG_PCT, .counter = FIRE_COUNTER_PCT, .weapon = 0, .counterWeapon = 0};
                candFire.bundle.components.push_back(fireComponent(ff));
            }
            // Candidate 2: Safe retreat to (4,2).
            CandidateBundle candSafe = makePosBundle(0, FMD_ORIG, FMD_SAFE, MD_COST, FMD_START_HP);

            std::vector<CandidateBundle> fmdCands{candWait, candFire, candSafe};
            std::vector<CandidateBundle> mechCands{makePosBundle(1, FMECH_ORIG, FMECH_ORIG, MECH_COST, FULL_HP)};
            std::vector<CandidateBundle> infCands{makePosBundle(2, FINF_ORIG, FINF_ORIG, INF_COST, FULL_HP)};
            AssignmentInput in;
            in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            in.unitLinks = {{ID_FMD, FMD_ORIG}, {ID_FMECH, FMECH_ORIG}, {ID_FINF, FINF_ORIG}, {ID_EMD, EMD_POS}};
            in.actors = {{0, ID_FMD, fmdCands}, {1, ID_FMECH, mechCands}, {2, ID_FINF, infCands}};
            TurnPlan tp;
            const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_FMD, fmdCands[0]));
            tp.claimDestination(a0, FMD_ORIG);
            const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_FMECH, mechCands[0]));
            tp.claimDestination(a1, FMECH_ORIG);
            const auto a2 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_FINF, infCands[0]));
            tp.claimDestination(a2, FINF_ORIG);
            const std::vector<MasterActorSelection> msSel{
                {ID_FMD, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {ID_FMECH, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {ID_FINF, a2, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
            };
            const auto msOrd = tp.executionOrder().order;
            const auto built = buildMasterAssignmentProblem(in, {
                .sessionIdentity = SESS_MS,
                .selections = msSel,
                .pIncumbentPlan = &tp,
                .incumbentExecutionOrder = msOrd,
            });
            PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                .width = MS_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
            });
            const std::vector<PropertyFacts> msProps{
                PropertyFacts{.x = FAC_TILE.x, .y = FAC_TILE.y, .ownerId = 0, .visible = true, .capturable = true, .canProduce = true},
                PropertyFacts{.x = CITY_TILE.x, .y = CITY_TILE.y, .ownerId = 0, .visible = true, .capturable = true, .canProduce = false},
            };
            const ReplyBoard board{.width = MS_W, .height = MS_H, .combat = locPtr};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            loc.workLeft = &work;
            UnifiedTeamEvaluator eval(*built.problem, know, field, msProps, loc, board, 1, work, dummyHq, dummySlots);

            // Direct computeRepairValue continuity check: 0.1 HP vs 0.0 HP delta is bounded by 0.1/10 * embodiedCap, zero off-site repair credit.
            ReplyPassEvaluation rp01 = evaluateReplyPassPlan(*built.problem, std::vector<int>{0, 0, 0}, board);
            rp01.actors[0].stepsAfterReply = 1;
            rp01.realAfterReply[0] = FMD_AFTER_WAIT_HP;
            ReplyPassEvaluation rp00 = evaluateReplyPassPlan(*built.problem, std::vector<int>{1, 0, 0}, board);
            rp00.actors[0].stepsAfterReply = 0;
            rp00.realAfterReply[0] = 0.0;
            const MilliFunds rep01 = eval.testRepairValue(rp01);
            const MilliFunds rep00 = eval.testRepairValue(rp00);
            expect(rep01 < 0 && rep00 < 0 && std::abs(rep01 - rep00) <= MAX_DIFF_01_00,
                   "v4.22 Max Strike Bug 1 test: computeRepairValue has continuous HP-proportional embodied loss and zero <1.0 HP off-site repair bonus");

            // Full evaluator check: FIRE @(7,0) and safe retreat both strictly beat suicidal bait-pin WAIT @(7,0).
            const UnifiedTeamScore scWait = eval.evaluate(std::array<int, ACTOR_COUNT_THREE>{0, 0, 0});
            const UnifiedTeamScore scFire = eval.evaluate(std::array<int, ACTOR_COUNT_THREE>{1, 0, 0});
            const UnifiedTeamScore scSafe = eval.evaluate(std::array<int, ACTOR_COUNT_THREE>{2, 0, 0});
            expect(scWait.valid && scFire.valid && scSafe.valid &&
                       scFire.strictlyBetterThan(scWait) && scSafe.strictlyBetterThan(scWait),
                   "v4.22 Max Strike Bug 2 test: FIRE @(7,0) and safe retreat both strictly beat bait-pin WAIT @(7,0) with no phantom fireTurn>1 Mech pursuit");
        }

        // 5. Exact-tie partial capture preservation (Cross Isles Day 2): do not cancel a 10/20 capture on an exact economic tie.
        {
            constexpr MilliFunds TIED_ECON = -120'000'000;
            constexpr std::int64_t GEO_FINISH = -2;
            constexpr std::int64_t GEO_ABANDON = 0;
            constexpr std::int32_t PARTIAL_CAP_PTS = 10;
            UnifiedTeamScore finishScore;
            finishScore.valid = true;
            finishScore.worstHqRank = {TerminalClass::Unresolved, 0, 0, 0};
            finishScore.worstEconomicValue = TIED_ECON;
            finishScore.abandonedCapturePoints = 0;
            finishScore.geodesicProgress = GEO_FINISH;

            UnifiedTeamScore abandonScore = finishScore;
            abandonScore.abandonedCapturePoints = PARTIAL_CAP_PTS;
            abandonScore.geodesicProgress = GEO_ABANDON;

            expect(finishScore.strictlyBetterThan(abandonScore) && !abandonScore.strictlyBetterThan(finishScore),
                   "v4.22 capture tie-break test: preserving partial capture strictly beats canceling it on an exact economic tie");

            UnifiedTeamScore richerAbandon = abandonScore;
            richerAbandon.worstEconomicValue = TIED_ECON + 1;
            expect(richerAbandon.strictlyBetterThan(finishScore),
                   "v4.22 capture tie-break test: strictly higher economic value still overrides partial-capture preservation");
        }

        // 9. Exact max-weight bipartite matching monotonicity (Flak Attack Day 1): retreating Bombers must never raise forwardCoverage.
        {
            constexpr int FA_W = 15;
            constexpr int FA_H = 10;
            constexpr int SESS_FA = 9426;
            constexpr int BOMBER_MOVE = 7;
            constexpr int HELI_MOVE = 6;
            constexpr int FLAK_MOVE = 6;
            constexpr int ROCKET_MOVE = 5;
            constexpr int MISSILE_MOVE = 4;
            constexpr int ROCKET_MIN_R = 3;
            constexpr int ROCKET_MAX_R = 5;
            constexpr int ACTOR_COUNT_THREE = 3;
            constexpr MilliFunds BOMBER_COST = 22'000'000;
            constexpr MilliFunds HELI_COST = 9'000'000;
            constexpr MilliFunds ROCKET_COST = 15'000'000;
            constexpr MilliFunds MISSILE_COST = 12'000'000;
            constexpr MilliFunds FLAK_COST = 8'000'000;
            constexpr double BMB_VS_SOFT = 105.0;
            constexpr double BMB_VS_FLAK = 95.0;
            constexpr double FLAK_VS_BMB = 90.0;
            constexpr double HELI_VS_SOFT = 65.0;
            constexpr double HELI_VS_FLAK = 25.0;
            constexpr double FLAK_VS_HELI = 144.0;
            constexpr int ID_BMB1 = 42601;
            constexpr int ID_BMB2 = 42602;
            constexpr int ID_HELI = 42603;
            constexpr int ID_ERKT = 42604;
            constexpr int ID_EMSL = 42605;
            constexpr int ID_EFLK1 = 42606;
            constexpr int ID_EFLK2 = 42607;
            constexpr int KI_ERKT = 3;
            constexpr int KI_EMSL = 4;
            constexpr int KI_EFLK1 = 5;
            constexpr int KI_EFLK2 = 6;
            constexpr TilePoint B1_ORIG{4, 1};
            constexpr TilePoint B1_RETREAT{0, 1};
            constexpr TilePoint B1_ADVANCE{8, 1};
            constexpr TilePoint B2_ORIG{6, 2};
            constexpr TilePoint B2_RETREAT{1, 0};
            constexpr TilePoint B2_ADVANCE{9, 2};
            constexpr TilePoint HELI_ORIG{5, 4};
            constexpr TilePoint ERKT_POS{13, 4};
            constexpr TilePoint EMSL_POS{9, 8};
            constexpr TilePoint EFLK1_POS{12, 6};
            constexpr TilePoint EFLK2_POS{13, 6};

            MobilityCostGrid g(FA_W, FA_H);
            for (int y = 0; y < FA_H; ++y)
                for (int x = 0; x < FA_W; ++x)
                    g.setTileCost(x, y, 1);
            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & loc = *locPtr;
            loc.width = FA_W;
            loc.height = FA_H;
            loc.grids.push_back(g);
            loc.units = {
                makePawn(ID_BMB1, B1_ORIG, BOMBER_MOVE, BOMBER_COST, false),
                makePawn(ID_BMB2, B2_ORIG, BOMBER_MOVE, BOMBER_COST, false),
                makePawn(ID_HELI, HELI_ORIG, HELI_MOVE, HELI_COST, false),
                makePawn(ID_ERKT, ERKT_POS, ROCKET_MOVE, ROCKET_COST, true),
                makePawn(ID_EMSL, EMSL_POS, MISSILE_MOVE, MISSILE_COST, true),
                makePawn(ID_EFLK1, EFLK1_POS, FLAK_MOVE, FLAK_COST, true),
                makePawn(ID_EFLK2, EFLK2_POS, FLAK_MOVE, FLAK_COST, true),
            };
            loc.weapon = [](int att, int def, int dist) -> double {
                if (att == 0 || att == 1)
                {
                    if (dist != 1) return 0.0;
                    if (def == KI_ERKT || def == KI_EMSL) return BMB_VS_SOFT;
                    if (def == KI_EFLK1 || def == KI_EFLK2) return BMB_VS_FLAK;
                    return 0.0;
                }
                if (att == 2)
                {
                    if (dist != 1) return 0.0;
                    if (def == KI_ERKT || def == KI_EMSL) return HELI_VS_SOFT;
                    if (def == KI_EFLK1 || def == KI_EFLK2) return HELI_VS_FLAK;
                    return 0.0;
                }
                if ((att == KI_EFLK1 || att == KI_EFLK2) && dist == 1)
                {
                    if (def == 0 || def == 1) return FLAK_VS_BMB;
                    if (def == 2) return FLAK_VS_HELI;
                }
                return 0.0;
            };
            const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(FA_W, FA_H, {
                makeKnownUnit(B1_ORIG, 0, BOMBER_MOVE, 1, 1, true, false),
                makeKnownUnit(B2_ORIG, 0, BOMBER_MOVE, 1, 1, true, false),
                makeKnownUnit(HELI_ORIG, 0, HELI_MOVE, 1, 1, true, false),
                makeKnownUnit(ERKT_POS, 1, ROCKET_MOVE, ROCKET_MIN_R, ROCKET_MAX_R, false, false),
                makeKnownUnit(EMSL_POS, 1, MISSILE_MOVE, ROCKET_MIN_R, ROCKET_MAX_R, false, false),
                makeKnownUnit(EFLK1_POS, 1, FLAK_MOVE, 1, 1, true, false),
                makeKnownUnit(EFLK2_POS, 1, FLAK_MOVE, 1, 1, true, false),
            });
            std::vector<CandidateBundle> b1Cands{
                makePosBundle(0, B1_ORIG, B1_ORIG, BOMBER_COST, FULL_HP),
                makePosBundle(0, B1_ORIG, B1_RETREAT, BOMBER_COST, FULL_HP),
                makePosBundle(0, B1_ORIG, B1_ADVANCE, BOMBER_COST, FULL_HP),
            };
            std::vector<CandidateBundle> b2Cands{
                makePosBundle(1, B2_ORIG, B2_ORIG, BOMBER_COST, FULL_HP),
                makePosBundle(1, B2_ORIG, B2_RETREAT, BOMBER_COST, FULL_HP),
                makePosBundle(1, B2_ORIG, B2_ADVANCE, BOMBER_COST, FULL_HP),
            };
            std::vector<CandidateBundle> hCands{makePosBundle(2, HELI_ORIG, HELI_ORIG, HELI_COST, FULL_HP)};
            AssignmentInput in;
            in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            in.unitLinks = {{ID_BMB1, B1_ORIG}, {ID_BMB2, B2_ORIG}, {ID_HELI, HELI_ORIG},
                            {ID_ERKT, ERKT_POS}, {ID_EMSL, EMSL_POS}, {ID_EFLK1, EFLK1_POS}, {ID_EFLK2, EFLK2_POS}};
            in.actors = {{0, ID_BMB1, b1Cands}, {1, ID_BMB2, b2Cands}, {2, ID_HELI, hCands}};
            TurnPlan tp;
            const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_BMB1, b1Cands[0]));
            tp.claimDestination(a0, B1_ORIG);
            const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_BMB2, b2Cands[0]));
            tp.claimDestination(a1, B2_ORIG);
            const auto a2 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_HELI, hCands[0]));
            tp.claimDestination(a2, HELI_ORIG);
            const std::vector<MasterActorSelection> faSel{
                {ID_BMB1, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {ID_BMB2, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {ID_HELI, a2, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
            };
            const auto faOrd = tp.executionOrder().order;
            const auto built = buildMasterAssignmentProblem(in, {
                .sessionIdentity = SESS_FA, .selections = faSel,
                .pIncumbentPlan = &tp, .incumbentExecutionOrder = faOrd,
            });
            const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                .width = FA_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
            });
            const std::vector<PropertyFacts> props;
            const ReplyBoard board{.width = FA_W, .height = FA_H, .combat = locPtr};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            loc.workLeft = &work;
            UnifiedTeamEvaluator eval(*built.problem, know, field, props, loc, board, 1, work, dummyHq, dummySlots);
            const UnifiedTeamScore scStay = eval.evaluate(std::array<int, ACTOR_COUNT_THREE>{0, 0, 0});
            const UnifiedTeamScore scRetreat = eval.evaluate(std::array<int, ACTOR_COUNT_THREE>{1, 1, 0});
            const UnifiedTeamScore scAdvance = eval.evaluate(std::array<int, ACTOR_COUNT_THREE>{2, 2, 0});
            expect(scStay.valid && scRetreat.valid && scAdvance.valid &&
                       scStay.forwardCoverage > scRetreat.forwardCoverage &&
                       scAdvance.forwardCoverage >= scStay.forwardCoverage,
                   "v4.22 Flak Attack matching monotonicity test: exact bipartite flow prevents Bomber retreat inversion");
        }

        // 10. Predeployed zero-factory repair-pad capture valuation (Border Skirmish vs wrong-domain Flak Attack).
        {
            constexpr int BS_W = 12;
            constexpr int BS_H = 8;
            constexpr int SESS_BS = 9427;
            constexpr int REPAIR_MASK_GROUND = 1;
            constexpr int RAW_TOWN_INC = 1000;
            constexpr int CAP_PTS_NEAR = 16;
            constexpr int CAP_RATE_EIGHT = 8;
            constexpr int ID_HTNK = 42701;
            constexpr int ID_MECH = 42702;
            constexpr int ID_EINF = 42703;
            constexpr int ID_ETNK = 42704;
            constexpr int ACTOR_COUNT_TWO = 2;
            constexpr MilliFunds HTNK_COST = 16'000'000;
            constexpr double HTNK_VS_INF = 95.0;
            constexpr TilePoint HTNK_POS{4, 5};
            constexpr TilePoint HTNK_FIRE_POS{5, 5};
            constexpr TilePoint MECH_ORIG{4, 7};
            constexpr TilePoint TOWN_A{6, 7};
            constexpr TilePoint TOWN_B{6, 5};
            constexpr TilePoint ETNK_POS{11, 1};

            MobilityCostGrid g(BS_W, BS_H);
            for (int y = 0; y < BS_H; ++y)
                for (int x = 0; x < BS_W; ++x)
                    g.setTileCost(x, y, 1);
            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & loc = *locPtr;
            loc.width = BS_W;
            loc.height = BS_H;
            loc.grids.push_back(g);
            loc.observerFunds = 0;
            loc.enemyFunds = 0;
            loc.units = {
                makePawn(ID_HTNK, HTNK_POS, TANK_MOVE, HTNK_COST, false),
                makePawn(ID_MECH, MECH_ORIG, MECH_MOVE, MECH_COST, false),
                makePawn(ID_EINF, TOWN_B, CAP_MOVE, INF_COST, true, static_cast<double>(CAP_RATE_EIGHT)),
                makePawn(ID_ETNK, ETNK_POS, TANK_MOVE, TANK_COST, true),
            };
            loc.units[1].capper = true;
            loc.units[2].capper = true;
            loc.weapon = [](int att, int def, int dist) -> double {
                if (dist == 1 && att == 0 && def == 2) return HTNK_VS_INF;
                return 0.0;
            };
            loc.ownFire = [](int att, TilePoint, int def, double, double, std::array<int, 2>) -> OwnFireReport {
                if (att == 0 && def == 2)
                    return OwnFireReport{.damage = HTNK_VS_INF, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                return OwnFireReport{};
            };
            KnownUnit kMech = makeKnownUnit(MECH_ORIG, 0, MECH_MOVE, 1, 1, true, true);
            kMech.canCapture = true;
            kMech.captureRate = UNIT_HP_STEPS;
            KnownUnit kEinf = makeKnownUnit(TOWN_B, 1, CAP_MOVE, 1, 1, true, true, CAP_RATE_EIGHT);
            kEinf.canCapture = true;
            kEinf.capturePoints = CAP_PTS_NEAR;
            kEinf.captureRate = CAP_RATE_EIGHT;
            const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(BS_W, BS_H, {
                makeKnownUnit(HTNK_POS, 0, TANK_MOVE, 1, 1, true, false),
                kMech,
                kEinf,
                makeKnownUnit(ETNK_POS, 1, TANK_MOVE, 1, 1, true, false),
            });
            const std::vector<PropertyFacts> props = {
                PropertyFacts{
                    .buildingIndex = 0, .x = TOWN_A.x, .y = TOWN_A.y, .buildingId = QStringLiteral("TOWN"),
                    .ownerId = NO_OWNER, .visible = true, .baseIncome = 0, .incomePerTurn = 0,
                    .rawIncomePerTurn = RAW_TOWN_INC, .capturable = true, .canProduce = false,
                    .repairTypeMask = REPAIR_MASK_GROUND,
                },
                PropertyFacts{
                    .buildingIndex = 1, .x = TOWN_B.x, .y = TOWN_B.y, .buildingId = QStringLiteral("TOWN"),
                    .ownerId = NO_OWNER, .visible = true, .baseIncome = 0, .incomePerTurn = 0,
                    .rawIncomePerTurn = RAW_TOWN_INC, .capturable = true, .canProduce = false,
                    .repairTypeMask = REPAIR_MASK_GROUND,
                    .capturerIndex = 2, .capturePoints = CAP_PTS_NEAR, .captureRate = CAP_RATE_EIGHT,
                    .captureTurnsRemaining = 1,
                },
            };

            CandidateBundle mechWaitOnTown = makePosBundle(1, MECH_ORIG, TOWN_A, MECH_COST, FULL_HP);
            CandidateBundle mechCapTown = makePosBundle(1, MECH_ORIG, TOWN_A, MECH_COST, FULL_HP);
            {
                CaptureFacts cf;
                cf.income = {0, 0};
                cf.ownerBefore = OwnerSign::Neutral;
                cf.ownerAfter = OwnerSign::Ours;
                cf.turnsUntilOwned = 1;
                mechCapTown.bundle.components.push_back(captureComponent(cf));
            }
            CandidateBundle htnkWait = makePosBundle(0, HTNK_POS, HTNK_POS, HTNK_COST, FULL_HP);
            CandidateBundle htnkKillCap = makePosBundle(0, HTNK_POS, HTNK_FIRE_POS, HTNK_COST, FULL_HP);
            {
                FireFacts ff;
                ff.targetUnitId = 2;
                ff.targetReplacementCost = INF_COST;
                ff.targetHpSteps = CAP_RATE_EIGHT;
                ff.targetRealHp = static_cast<double>(CAP_RATE_EIGHT);
                ff.damageSteps = CAP_RATE_EIGHT;
                ff.counterSteps = 0;
                ff.isolated = OwnFireReport{.damage = HTNK_VS_INF, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                htnkKillCap.bundle.components.push_back(fireComponent(ff));
            }
            std::vector<CandidateBundle> htnkCands{htnkWait, htnkKillCap};
            std::vector<CandidateBundle> mechCands{mechWaitOnTown, mechCapTown};
            AssignmentInput in;
            in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            in.unitLinks = {{ID_HTNK, HTNK_POS}, {ID_MECH, MECH_ORIG}, {ID_EINF, TOWN_B}, {ID_ETNK, ETNK_POS}};
            in.actors = {{0, ID_HTNK, htnkCands}, {1, ID_MECH, mechCands}};
            TurnPlan tp;
            const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_HTNK, htnkCands[0]));
            tp.claimDestination(a0, HTNK_POS);
            const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_MECH, mechCands[0]));
            tp.claimDestination(a1, TOWN_A);
            const std::vector<MasterActorSelection> bsSel{
                {ID_HTNK, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {ID_MECH, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
            };
            const auto bsOrd = tp.executionOrder().order;
            const auto built = buildMasterAssignmentProblem(in, {
                .sessionIdentity = SESS_BS, .selections = bsSel,
                .pIncumbentPlan = &tp, .incumbentExecutionOrder = bsOrd,
            });
            const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                .width = BS_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
            });
            const ReplyBoard board{.width = BS_W, .height = BS_H, .combat = locPtr};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            loc.workLeft = &work;
            UnifiedTeamEvaluator eval(*built.problem, know, field, props, loc, board, 1, work, dummyHq, dummySlots);
            const UnifiedTeamScore scWaitTown = eval.evaluate(std::array<int, ACTOR_COUNT_TWO>{0, 0});
            const UnifiedTeamScore scCapTown = eval.evaluate(std::array<int, ACTOR_COUNT_TWO>{0, 1});
            const UnifiedTeamScore scKillEnemyCap = eval.evaluate(std::array<int, ACTOR_COUNT_TWO>{1, 1});
            expect(scWaitTown.valid && scCapTown.valid && scKillEnemyCap.valid &&
                       scCapTown.postReplyStock > scWaitTown.postReplyStock &&
                       scCapTown.strictlyBetterThan(scWaitTown) &&
                       scKillEnemyCap.postReplyStock > scCapTown.postReplyStock,
                   "v4.22 predeployed repair-pad test: capturing neutral city beats WAIT on same tile and interrupting enemy cap raises repair stock");

            // Wrong-domain check: air-only army cannot repair on ground town, so extra town yields 0 marginal stock.
            auto airLocPtr = std::make_shared<CombatTerrain>(loc);
            airLocPtr->canRepairOnTerrain = [](int, TilePoint) { return false; };
            std::int64_t airWork = UNIFIED_SEARCH_WORK_BUDGET;
            airLocPtr->workLeft = &airWork;
            const ReplyBoard airBoard{.width = BS_W, .height = BS_H, .combat = airLocPtr};
            UnifiedTeamEvaluator airEval(*built.problem, know, field, props, *airLocPtr, airBoard, 1, airWork, dummyHq, dummySlots);
            const UnifiedTeamScore airWait = airEval.evaluate(std::array<int, ACTOR_COUNT_TWO>{0, 0});
            const UnifiedTeamScore airCap = airEval.evaluate(std::array<int, ACTOR_COUNT_TWO>{0, 1});
            expect(airWait.valid && airCap.valid && airWait.postReplyStock == 0 && airCap.postReplyStock == 0,
                   "v4.22 predeployed wrong-domain test: ground towns yield zero repair stock when no units can repair on them");
        }

        // 12a. Coupled Load-and-Sail ordering edge, ferry continuation gain, and finite geodesic clamping on island map.
        {
            constexpr int M3_W = 11;
            constexpr int M3_H = 5;
            constexpr int SEA_MIN_X = 3;
            constexpr int SEA_MAX_X = 5;
            constexpr int PORT_X = 2;
            constexpr int SHOAL_X = 6;
            constexpr int ROW_Y = 2;
            constexpr int SESS_M3A = 9431;
            constexpr int ID_INF = 43101;
            constexpr int ID_LANDER = 43102;
            constexpr int LANDER_MOVE = 6;
            constexpr int UNIT_TYPE_INF = 4;
            constexpr int UNIT_TYPE_NAVAL = 16;
            constexpr MilliFunds LANDER_COST = 12'000'000;
            constexpr int RAW_TOWN_INC = 1000;
            constexpr int ACTOR_COUNT_TWO = 2;
            constexpr TilePoint INF_ORIG{1, ROW_Y};
            constexpr TilePoint LANDER_ORIG{PORT_X, ROW_Y};
            constexpr TilePoint LANDER_SAIL{SHOAL_X, ROW_Y};
            constexpr TilePoint OUTER_TOWN_A{SHOAL_X + 1, ROW_Y};
            constexpr TilePoint OUTER_TOWN_B{SHOAL_X + 2, ROW_Y};

            MobilityCostGrid footGrid(M3_W, M3_H);
            MobilityCostGrid seaGrid(M3_W, M3_H);
            for (int y = 0; y < M3_H; ++y)
            {
                for (int x = 0; x < M3_W; ++x)
                {
                    const bool isSea = x >= SEA_MIN_X && x <= SEA_MAX_X;
                    const bool isPortOrShoal = x == PORT_X || x == SHOAL_X;
                    footGrid.setTileCost(x, y, isSea ? IMPASSABLE_COST : 1);
                    seaGrid.setTileCost(x, y, (isSea || isPortOrShoal) ? 1 : IMPASSABLE_COST);
                }
            }

            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & loc = *locPtr;
            loc.width = M3_W;
            loc.height = M3_H;
            loc.grids = {footGrid, seaGrid};
            CombatPawn pInf = makePawn(ID_INF, INF_ORIG, CAP_MOVE, INF_COST, false);
            pInf.capper = true;
            pInf.unitType = UNIT_TYPE_INF;
            pInf.grid = 0;
            pInf.travelGrid = 0;
            CombatPawn pLander = makePawn(ID_LANDER, LANDER_ORIG, LANDER_MOVE, LANDER_COST, false);
            pLander.unitType = UNIT_TYPE_NAVAL;
            pLander.grid = 1;
            pLander.travelGrid = 1;
            pLander.loadingPlace = 2;
            pLander.transportCapacity = true;
            pLander.compatiblePassengerKis = {0};
            loc.units = {pInf, pLander};
            loc.weapon = [](int, int, int) -> double { return 0.0; };

            KnownUnit kInf = makeKnownUnit(INF_ORIG, 0, CAP_MOVE, 1, 1, true, true);
            kInf.canCapture = true;
            kInf.captureRate = UNIT_HP_STEPS;
            KnownUnit kLander = makeKnownUnit(LANDER_ORIG, 0, LANDER_MOVE, 0, 0, false, false);
            const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(M3_W, M3_H, {kInf, kLander});
            const std::vector<PropertyFacts> props = {
                PropertyFacts{
                    .buildingIndex = 0, .x = OUTER_TOWN_A.x, .y = OUTER_TOWN_A.y,
                    .buildingId = QStringLiteral("TOWN"), .ownerId = NO_OWNER, .visible = true,
                    .baseIncome = RAW_TOWN_INC, .incomePerTurn = RAW_TOWN_INC, .rawIncomePerTurn = RAW_TOWN_INC,
                    .capturable = true, .canProduce = false,
                },
                PropertyFacts{
                    .buildingIndex = 1, .x = OUTER_TOWN_B.x, .y = OUTER_TOWN_B.y,
                    .buildingId = QStringLiteral("TOWN"), .ownerId = NO_OWNER, .visible = true,
                    .baseIncome = RAW_TOWN_INC, .incomePerTurn = RAW_TOWN_INC, .rawIncomePerTurn = RAW_TOWN_INC,
                    .capturable = true, .canProduce = false,
                },
            };

            CandidateBundle infWait = makePosBundle(0, INF_ORIG, INF_ORIG, INF_COST, FULL_HP);
            CandidateBundle infLoad = makePosBundle(0, INF_ORIG, LANDER_ORIG, INF_COST, FULL_HP);
            {
                ServiceFacts sf;
                sf.partnerUnitId = 1;
                sf.serviceKind = ServiceActionKind::Load;
                sf.transportSlotsAvailable = 2;
                infLoad.bundle.components.push_back(serviceComponent(sf));
            }
            CandidateBundle landerWait = makePosBundle(1, LANDER_ORIG, LANDER_ORIG, LANDER_COST, FULL_HP);
            CandidateBundle landerSail = makePosBundle(1, LANDER_ORIG, LANDER_SAIL, LANDER_COST, FULL_HP);

            std::vector<CandidateBundle> infCands{infWait, infLoad};
            std::vector<CandidateBundle> landerCands{landerWait, landerSail};
            AssignmentInput in;
            in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            in.unitLinks = {{ID_INF, INF_ORIG}, {ID_LANDER, LANDER_ORIG}};
            in.actors = {{0, ID_INF, infCands}, {1, ID_LANDER, landerCands}};
            TurnPlan tp;
            const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_INF, infCands[0]));
            tp.claimDestination(a0, INF_ORIG);
            const auto a1 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_LANDER, landerCands[0]));
            tp.claimDestination(a1, LANDER_ORIG);
            const std::vector<MasterActorSelection> sel{
                {ID_INF, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {ID_LANDER, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
            };
            const auto ord = tp.executionOrder().order;
            const auto built = buildMasterAssignmentProblem(in, {
                .sessionIdentity = SESS_M3A, .selections = sel,
                .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
            });
            const std::array<int, ACTOR_COUNT_TWO> loadAndSail{1, 1};
            const auto replayRes = replayMasterAssignment(*built.problem, loadAndSail, in.replyPrediction, false);
            const auto execOrd = replayRes.plan.executionOrder();
            int loadPos = -1;
            int sailPos = -1;
            for (int i = 0; i < static_cast<int>(execOrd.order.size()); ++i)
            {
                const auto uid = replayRes.plan.action(execOrd.order[static_cast<std::size_t>(i)]).unitId;
                if (uid == ID_INF) loadPos = i;
                if (uid == ID_LANDER) sailPos = i;
            }
            expect(replayRes.error == MasterAssignmentReplayError::None &&
                       execOrd.cycleMembers.empty() && loadPos >= 0 && sailPos >= 0 && loadPos < sailPos,
                   "v4.22 M3 ACTION_LOAD ordering test: passenger ACTION_LOAD executes strictly before Lander sail");

            const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                .width = M3_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
            });
            const ReplyBoard board{.width = M3_W, .height = M3_H, .combat = locPtr};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            loc.workLeft = &work;
            UnifiedTeamEvaluator eval(*built.problem, know, field, props, loc, board, 1, work, dummyHq, dummySlots);
            const UnifiedTeamScore scWait = eval.evaluate(std::array<int, ACTOR_COUNT_TWO>{0, 0});
            const UnifiedTeamScore scLoadSail = eval.evaluate(loadAndSail);
            expect(scWait.valid && scLoadSail.valid &&
                       scWait.geodesicProgress > -1'000'000 &&
                       scLoadSail.strictlyBetterThan(scWait),
                   "v4.22 M3 Load-and-Sail & geodesic clamp test: loading and sailing toward island beats idling with finite geodesicProgress");
        }

        // 12b. Fuel point-of-no-return conservation on full-HP Bomber.
        {
            constexpr int FUEL_W = 12;
            constexpr int FUEL_H = 5;
            constexpr int ROW_Y = 2;
            constexpr int SESS_FUEL = 9432;
            constexpr int ID_BOMBER = 43201;
            constexpr int BOMBER_MOVE = 7;
            constexpr int BOMBER_MAX_FUEL = 99;
            constexpr int BOMBER_FUEL_NOW = 10;
            constexpr int BOMBER_DAILY_FUEL = 5;
            constexpr int UNIT_TYPE_AIR = 8;
            constexpr MilliFunds BOMBER_COST = 22'000'000;
            constexpr TilePoint AIRPORT_TILE{0, ROW_Y};
            constexpr TilePoint BOMBER_ORIG{5, ROW_Y};
            constexpr TilePoint AWAY_TILE{10, ROW_Y};

            MobilityCostGrid airGrid(FUEL_W, FUEL_H);
            for (int y = 0; y < FUEL_H; ++y)
                for (int x = 0; x < FUEL_W; ++x)
                    airGrid.setTileCost(x, y, 1);

            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & loc = *locPtr;
            loc.width = FUEL_W;
            loc.height = FUEL_H;
            loc.grids.push_back(airGrid);
            CombatPawn pBomber = makePawn(ID_BOMBER, BOMBER_ORIG, BOMBER_MOVE, BOMBER_COST, false);
            pBomber.unitType = UNIT_TYPE_AIR;
            pBomber.fuel = BOMBER_FUEL_NOW;
            pBomber.maxFuel = BOMBER_MAX_FUEL;
            pBomber.dailyFuelCost = BOMBER_DAILY_FUEL;
            loc.units = {pBomber};
            loc.weapon = [](int, int, int) -> double { return 0.0; };
            loc.canRepairOnTerrain = [=](int, TilePoint t) { return t == AIRPORT_TILE; };

            const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(FUEL_W, FUEL_H, {
                makeKnownUnit(BOMBER_ORIG, 0, BOMBER_MOVE, 1, 1, true, true),
            });
            const std::vector<PropertyFacts> props = {
                PropertyFacts{
                    .buildingIndex = 0, .x = AIRPORT_TILE.x, .y = AIRPORT_TILE.y,
                    .buildingId = QStringLiteral("AIRPORT"), .ownerId = 0, .visible = true,
                    .baseIncome = 1000, .incomePerTurn = 1000, .rawIncomePerTurn = 1000,
                    .capturable = true, .canProduce = true, .repairTypeMask = UNIT_TYPE_AIR,
                },
            };

            CandidateBundle flyAway = makePosBundle(0, BOMBER_ORIG, AWAY_TILE, BOMBER_COST, FULL_HP);
            CandidateBundle refuel = makePosBundle(0, BOMBER_ORIG, AIRPORT_TILE, BOMBER_COST, FULL_HP);
            std::vector<CandidateBundle> cands{flyAway, refuel};
            AssignmentInput in;
            in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            in.unitLinks = {{ID_BOMBER, BOMBER_ORIG}};
            in.actors = {{0, ID_BOMBER, cands}};
            TurnPlan tp;
            const auto a0 = tp.addAction(plannedActionFrom(in.actionIds, in.unitLinks, ID_BOMBER, cands[0]));
            tp.claimDestination(a0, AWAY_TILE);
            const std::vector<MasterActorSelection> sel{{ID_BOMBER, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
            const auto ord = tp.executionOrder().order;
            const auto built = buildMasterAssignmentProblem(in, {
                .sessionIdentity = SESS_FUEL, .selections = sel,
                .pIncumbentPlan = &tp, .incumbentExecutionOrder = ord,
            });
            const PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                .width = FUEL_W, .horizon = DEFAULT_ECONOMIC_RELEVANCE_HORIZON,
                .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS, .movementPoints = CAP_MOVE,
                .rowX = 0, .carried = 0, .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
            });
            const ReplyBoard board{.width = FUEL_W, .height = FUEL_H, .combat = locPtr};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            loc.workLeft = &work;
            UnifiedTeamEvaluator eval(*built.problem, know, field, props, loc, board, 1, work, dummyHq, dummySlots);
            const UnifiedTeamScore scAway = eval.evaluate(std::array<int, 1>{0});
            const UnifiedTeamScore scRefuel = eval.evaluate(std::array<int, 1>{1});
            expect(scAway.valid && scRefuel.valid &&
                       scRefuel.worstEconomicValue >= scAway.worstEconomicValue + BOMBER_COST,
                   "v4.22 M3 fuel conservation test: full-HP Bomber returns to Airport instead of flying past point of no return");
        }
    }
}
