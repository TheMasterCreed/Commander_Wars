#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O1,no-var-tracking,no-var-tracking-assignments")
#endif
#include "tests/coordinator_ai/unifiedteamvalue_common.h"

namespace V510RegressionTests
{
    using namespace Coordinator;
    using UnifiedTeamValueTests::ExpectFn;
    using UnifiedTeamValueTests::makeAvTmpl;
    using UnifiedTeamValueTests::makeKnown;
    using UnifiedTeamValueTests::makePawn;
    using UnifiedTeamValueTests::makePosCand;

    namespace
    {
        constexpr int CAP_POINTS = 20, CAP_RATE_FULL = 10, HORIZON_STD = 10;
        constexpr MilliFunds COST_INF = 1'000'000, COST_MECH = 3'000'000, COST_RECON = 4'000'000;
        constexpr MilliFunds COST_TANK = 7'000'000, COST_BLACK_BOAT = 7'500'000, COST_LANDER = 12'000'000;
        constexpr MilliFunds COST_CRUISER = 18'000'000, COST_SUB = 20'000'000, COST_BSHIP = 28'000'000;
        constexpr MilliFunds COST_MEGATANK = 28'000'000, INCOME_CITY = 1'000'000;
        constexpr qint32 RAW_INCOME_CITY = 1000;
        constexpr int MP_INF = 3, MP_MEGATANK = 4, MP_BSHIP = 5, MP_SHIP = 6, MP_BOAT = 7, MP_RECON = 8;
        constexpr int BSHIP_MIN_R = 2, BSHIP_MAX_R = 6;
        constexpr std::int64_t TEST_WORK = 20'000'000;

        MobilityCostGrid makeGrid(int w, int h, const std::function<bool(int, int)> & passable = {})
        {
            MobilityCostGrid g(w, h);
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x)
                    g.setTileCost(x, y, (!passable || passable(x, y)) ? 1 : -1);
            return g;
        }
        ProductionUnitTemplate makeInfTmpl(std::vector<double> vsTmpl, std::vector<double> vsEnemy = {})
        {
            auto t = makeAvTmpl(QStringLiteral("INFANTRY"), COST_INF, MP_INF, 1, 1, 0, true, true, std::move(vsTmpl));
            t.captureRate = CAP_RATE_FULL; t.gridId = 0; t.baseDamageVsEnemy = std::move(vsEnemy); return t;
        }
        ProductionUnitTemplate makeTrTmpl(const QString & id, MilliFunds cost, int mp, int gridId, std::size_t nTmpl, std::vector<int> carries)
        {
            auto t = makeAvTmpl(id, cost, mp, 1, 1, 0, true, false, std::vector<double>(nTmpl, 0.0));
            t.hasWeapons = false; t.isTransporter = true; t.loadingPlace = 2;
            t.hasExplicitTransportList = true; t.transportableTemplateIndices = std::move(carries); t.gridId = gridId; return t;
        }
        UnifiedProductionSite makeSite(TilePoint t, OwnerSign owner, const char * bid, std::vector<int> tmpls)
        {
            return {.tile = t, .owner = owner, .buildingId = QString::fromLatin1(bid), .buildableTemplateIndices = std::move(tmpls)};
        }
        PropertyFacts makeCityFact(int x, int y, qint32 owner, bool canProduce = false, ObjectiveKind obj = ObjectiveKind::None)
        {
            return {.x = x, .y = y, .ownerId = owner, .visible = true, .baseIncome = RAW_INCOME_CITY,
                    .incomePerTurn = RAW_INCOME_CITY, .rawIncomePerTurn = RAW_INCOME_CITY,
                    .capturable = true, .objective = obj, .canProduce = canProduce};
        }
        KnownUnit makeKnownCap(TilePoint t, int owner, int mv = MP_INF, int capPts = 0, int hp = UNIT_HP_STEPS)
        {
            KnownUnit k = makeKnown(t, owner, mv, 1, 1, true, true, false);
            k.canCapture = true; k.captureRate = CAP_RATE_FULL; k.capturePoints = capPts; k.hpRounded = hp; return k;
        }
        CandidateBundle makeHpCand(int uIdx, TilePoint orig, TilePoint dest, MilliFunds cost, double hp,
                                   std::vector<ReplyShooterFacts> shooters = {}, double shotBase = 0.0)
        {
            CandidateBundle c = makePosCand(uIdx, orig, dest, cost);
            c.actor.hpSteps = static_cast<int>(hp);
            auto tf = std::make_shared<ReplyTileFacts>(); tf->target = dest; tf->shooters = std::move(shooters);
            auto rf = std::make_shared<ReplyFacts>(); rf->tile = tf; rf->actorRealHp = hp;
            if (!tf->shooters.empty()) rf->shots.assign(tf->shooters.size(), {.rawBase = shotBase, .withAmmo = shotBase});
            c.replyFacts = rf; return c;
        }
        PropertyStockField makeEmptyField(int w)
        {
            return PropertyStockDiagnosticFixture::line({.width = w, .horizon = HORIZON_STD, .points = CAP_POINTS,
                .rate = CAP_RATE_FULL, .movementPoints = MP_INF, .rowX = 0, .carried = 0,
                .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {}});
        }

        auto buildProb(std::uint64_t sessionId, const std::vector<KnownUnitLink> & links,
                                               std::vector<AssignmentActor> actors,
                                               std::vector<std::int32_t> stockRows)
        {
            AssignmentInput input;
            input.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            input.unitLinks = links;
            input.actors = std::move(actors);
            TurnPlan plan;
            std::vector<MasterActorSelection> sel;
            for (std::size_t i = 0; i < input.actors.size(); ++i)
            {
                const auto & a = input.actors[i];
                const auto actId = plan.addAction(
                    plannedActionFrom(input.actionIds, input.unitLinks, a.engineUnitId, a.candidates.front()));
                plan.claimDestination(actId, a.candidates.front().bundle.destination);
                if (const auto * comp = singleComponentOf(a.candidates.front().bundle); comp != nullptr && comp->kind == ComponentKind::Capture)
                    plan.claimCapture(actId, a.candidates.front().bundle.destination);
                sel.push_back({a.engineUnitId, actId, 0, MasterActorRole::Mutable, stockRows[i]});
            }
            const auto order = plan.executionOrder().order;
            return buildMasterAssignmentProblem(input, {
                .sessionIdentity = sessionId, .selections = sel,
                .pIncumbentPlan = &plan, .incumbentExecutionOrder = order});
        }

        UnifiedHqRankFn neutralHqFn()
        {
            return [](const ReplyPassEvaluation &) {
                return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                    {TerminalClass::Unresolved, 0, 0, 0}};
            };
        }

        UnifiedTeamEvaluator makeEval(const MasterAssignmentProblem & prob, const BattlefieldKnowledge & k,
                                      const PropertyStockField & field, std::span<const PropertyFacts> props,
                                      CombatTerrain & local, const ReplyBoard & board, std::int64_t & work)
        {
            local.workLeft = &work;
            return UnifiedTeamEvaluator(prob, k, field, props, local, board, 1, work, neutralHqFn(),
                                        [](const ReplyPassEvaluation &) { return 0; });
        }

        void testSiteCaptureProductionSurplus(ExpectFn expect)
        {
            constexpr int W = 12, H = 6, SEA_MIN = 4, SEA_MAX = 5, TANK_AMMO = 9;
            constexpr double INF_VS_TANK = 5.0, TANK_DMG = 55.0, TANK_VS_INF = 75.0;
            constexpr MilliFunds FUNDS = 6'000'000, INCOME = 5'000'000;

            auto tankBase = makeAvTmpl(QStringLiteral("LIGHT_TANK"), COST_TANK, MP_SHIP, 1, 1, TANK_AMMO, true, false,
                                       {TANK_VS_INF, TANK_DMG});
            tankBase.gridId = 0; tankBase.baseDamageVsEnemy = {TANK_DMG};
            tankBase.returnDamageFromEnemy = {TANK_DMG}; tankBase.enemyFirstStrikeVsMe = {TANK_DMG};
            tankBase.counterDamageWhenStruck = {TANK_DMG};

            // (a1) Multi-factory land map (Caustic Finale Day 4).
            {
                ProductionModelInput in;
                in.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                in.width = W; in.height = H; in.horizonTurns = HORIZON_STD;
                in.currentFunds = FUNDS; in.nextTurnIncome = INCOME;
                in.grids.push_back(makeGrid(W, H));
                in.templates = {makeInfTmpl({TANK_DMG, INF_VS_TANK}, {INF_VS_TANK}), tankBase};
                in.enemies.push_back({.knowledgeUnitIndex = 10, .tile = {11, 2}, .gridId = 0, .replacementCost = COST_TANK, .movementPoints = MP_SHIP});
                in.sites = {makeSite({1, 1}, OwnerSign::Ours, "FACTORY", {0, 1}),
                            makeSite({1, 4}, OwnerSign::Ours, "FACTORY", {0, 1}),
                            makeSite({8, 2}, OwnerSign::Neutral, "FACTORY", {0, 1})};
                for (const TilePoint p : {TilePoint{7, 2}, TilePoint{9, 2}, TilePoint{8, 4}, TilePoint{8, 2}})
                    in.properties.push_back({.tile = p, .income = INCOME_CITY, .owner = OwnerSign::Neutral});
                const UnifiedProductionModel model(in);
                expect(model.siteCaptureProductionSurplus({8, 2}, 1, HORIZON_STD) > 0,
                       "v5.10(a): multi-factory land neutral factory keeps positive siteCaptureProductionSurplus");
            }

            // (a2) Cross-water island neutral factory and port (Bead Islands).
            {
                constexpr int W2 = 14, SEA2_MIN = 9, SEA2_MAX = 10;
                constexpr MilliFunds FUNDS_ISL = 10'000'000, INCOME_ISL = 8'000'000;
                ProductionModelInput in;
                in.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                in.width = W2; in.height = H; in.horizonTurns = HORIZON_STD;
                in.currentFunds = FUNDS_ISL; in.nextTurnIncome = INCOME_ISL;
                in.grids = {
                    makeGrid(W2, H, [](int x, int y) {
                        return y > 0 && (x < SEA_MIN || (x > SEA_MAX && x < SEA2_MIN) || x > SEA2_MAX);
                    }),
                    makeGrid(W2, H, [](int x, int y) {
                        return y == 0 || (x >= SEA_MIN && x <= SEA_MAX) || (x >= SEA2_MIN && x <= SEA2_MAX) ||
                            (x == 3 && y == 3) || (x == 8 && y == 3) || (x == 11 && y == 3);
                    }),
                };
                auto tankI = tankBase;
                tankI.baseDamageVsTemplate = {TANK_VS_INF, TANK_DMG, 0.0};
                in.templates = {makeInfTmpl({TANK_DMG, INF_VS_TANK, 0.0}, {INF_VS_TANK}), tankI,
                                makeTrTmpl(QStringLiteral("BLACK_BOAT"), COST_BLACK_BOAT, MP_BOAT, 1, 3, {0})};
                in.enemies.push_back({.knowledgeUnitIndex = 10, .tile = {13, 2}, .gridId = 0, .replacementCost = COST_TANK, .movementPoints = MP_SHIP});
                in.friendlyPassengers.push_back({.tile = {6, 2}, .gridId = 0, .movementPoints = MP_INF,
                                                 .canCapture = true, .captureRate = CAP_RATE_FULL, .templateIndex = 0});
                in.sites = {makeSite({0, 2}, OwnerSign::Ours, "FACTORY", {0, 1}),
                            makeSite({1, 4}, OwnerSign::Ours, "FACTORY", {0, 1}),
                            makeSite({3, 3}, OwnerSign::Ours, "HARBOUR", {2}),
                            makeSite({7, 2}, OwnerSign::Neutral, "FACTORY", {0, 1}),
                            makeSite({8, 3}, OwnerSign::Neutral, "HARBOUR", {2})};
                for (const TilePoint p : {TilePoint{7, 2}, TilePoint{8, 3}, TilePoint{11, 2}, TilePoint{12, 2}, TilePoint{12, 4}})
                    in.properties.push_back({.tile = p, .income = INCOME_CITY, .owner = OwnerSign::Neutral});
                const UnifiedProductionModel model(in);
                expect(model.siteCaptureProductionSurplus({7, 2}, 1, HORIZON_STD) > 0,
                       "v5.10(a): cross-water island neutral factory keeps positive siteCaptureProductionSurplus");
                expect(model.siteCaptureProductionSurplus({8, 3}, 1, HORIZON_STD) > 0,
                       "v5.10(a): cross-water island neutral port keeps positive siteCaptureProductionSurplus");
            }
        }

        void testSameTurnBlackBoatAndInfantryCoPurchase(ExpectFn expect)
        {
            constexpr int W = 12, H = 6, SEA_MIN = 4, SEA_MAX = 5;
            constexpr MilliFunds FUNDS_D3 = 14'500'000, INCOME_D3 = 6'000'000;
            constexpr double INF_DMG = 55.0;

            ProductionModelInput in;
            in.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
            in.width = W; in.height = H; in.horizonTurns = HORIZON_STD;
            in.currentFunds = FUNDS_D3; in.nextTurnIncome = INCOME_D3;
            in.grids = {
                makeGrid(W, H, [](int x, int) { return x < SEA_MIN || x > SEA_MAX; }),
                makeGrid(W, H, [](int x, int y) { return (x >= SEA_MIN && x <= SEA_MAX) || (x == 3 && y == 3) || (x == 6 && y == 3); }),
            };
            in.templates = {makeInfTmpl({INF_DMG, 0.0}),
                            makeTrTmpl(QStringLiteral("BLACK_BOAT"), COST_BLACK_BOAT, MP_BOAT, 1, 2, {0})};
            in.sites = {makeSite({3, 3}, OwnerSign::Ours, "HARBOUR", {1}),
                        makeSite({1, 2}, OwnerSign::Ours, "FACTORY", {0}),
                        makeSite({1, 4}, OwnerSign::Ours, "FACTORY", {0})};
            for (int y = 1; y < H; ++y)
                in.properties.push_back({.tile = {7, y}, .income = INCOME_CITY, .owner = OwnerSign::Neutral});

            const UnifiedProductionModel model(in);
            const std::vector<TilePoint> openSites{{3, 3}, {1, 2}, {1, 4}};
            const ProductionPlan plan = model.planBuilds(openSites, FUNDS_D3);
            int boats = 0, infs = 0;
            for (const auto & o : plan.orders) {
                if (o.unitId == QStringLiteral("BLACK_BOAT")) ++boats;
                if (o.unitId == QStringLiteral("INFANTRY")) ++infs;
            }
            expect(boats == 1 && infs == 2, "v5.10(b): Day 3 co-purchases BLACK_BOAT plus 2 INFANTRY on same turn");
        }

        void testNoStrandedCrossIslandRecon(ExpectFn expect)
        {
            constexpr int W = 14, H = 6, SEA1_MIN = 3, SEA1_MAX = 4, SEA2_MIN = 9, SEA2_MAX = 10;
            constexpr MilliFunds FUNDS_D8 = 16'000'000, INCOME_D8 = 8'000'000;
            constexpr double INF_DMG = 55.0, RECON_VS_INF = 70.0, RECON_VS_RECON = 35.0, INF_VS_RECON = 12.0;

            ProductionModelInput in;
            in.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
            in.width = W; in.height = H; in.horizonTurns = HORIZON_STD;
            in.currentFunds = FUNDS_D8; in.nextTurnIncome = INCOME_D8;
            in.grids = {
                makeGrid(W, H, [](int x, int) { return x < SEA1_MIN || (x > SEA1_MAX && x < SEA2_MIN) || x > SEA2_MAX; }),
                makeGrid(W, H, [](int x, int y) {
                    return (x >= SEA1_MIN && x <= SEA1_MAX) || (x >= SEA2_MIN && x <= SEA2_MAX) ||
                        (x == 2 && y == 3) || (x == 5 && y == 3) || (x == 8 && y == 3) || (x == 11 && y == 3);
                }),
            };
            auto reconT = makeAvTmpl(QStringLiteral("RECON"), COST_RECON, MP_RECON, 1, 1, 0, true, false,
                                     {RECON_VS_INF, RECON_VS_RECON, 0.0});
            reconT.gridId = 0; reconT.baseDamageVsEnemy = {RECON_VS_INF};
            reconT.returnDamageFromEnemy = {INF_VS_RECON}; reconT.enemyFirstStrikeVsMe = {INF_VS_RECON};
            reconT.counterDamageWhenStruck = {RECON_VS_INF};
            in.templates = {makeInfTmpl({INF_DMG, INF_VS_RECON, 0.0}, {INF_DMG}), reconT,
                            makeTrTmpl(QStringLiteral("LANDER"), COST_LANDER, MP_SHIP, 1, 3, {0, 1})};
            in.enemies.push_back({.knowledgeUnitIndex = 10, .tile = {12, 3}, .gridId = 0,
                                  .replacementCost = COST_INF, .movementPoints = MP_INF, .canCapture = true});
            for (const TilePoint pt : {TilePoint{6, 3}, TilePoint{7, 3}})
                in.friendlyPassengers.push_back({.tile = pt, .gridId = 0, .movementPoints = MP_INF,
                                                 .canCapture = true, .captureRate = CAP_RATE_FULL, .templateIndex = 0});
            for (int y = 1; y <= 4; ++y)
                in.properties.push_back({.tile = {12, y}, .income = INCOME_CITY, .owner = OwnerSign::Neutral});
            in.sites = {makeSite({5, 3}, OwnerSign::Ours, "HARBOUR", {2}),
                        makeSite({1, 4}, OwnerSign::Ours, "FACTORY", {0, 1})};
            const UnifiedProductionModel model(in);
            const std::vector<TilePoint> openSites{{5, 3}, {1, 4}};
            const ProductionPlan plan = model.planBuilds(openSites, FUNDS_D8);
            const bool strandedRecon = std::ranges::any_of(plan.orders, [](const ProductionBuildOrder & o) {
                return o.unitId == QStringLiteral("RECON") && o.tile == TilePoint{1, 4};
            });
            expect(!strandedRecon, "v5.10(c): zero stranded cross-island RECON when LANDER slots are spoken for");
        }

        void testPartialCaptureProtectedOverUnthreatenedOwnHq(ExpectFn expect)
        {
            constexpr int W = 12, H = 6, SESS = 5100, ID_INF = 5101, ID_EN = 5102;
            constexpr TilePoint OWN_HQ{3, 2}, NEUTRAL_FAC{5, 1}, FAR_ENEMY{11, 5};
            constexpr double INF_DMG = 55.0;

            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & local = *locPtr;
            local.width = W; local.height = H; local.grids.push_back(makeGrid(W, H));
            auto pInf = makePawn(ID_INF, NEUTRAL_FAC, MP_INF, COST_INF, false, false, 0, 0); pInf.capper = true;
            auto pEn = makePawn(ID_EN, FAR_ENEMY, MP_INF, COST_INF, true, false, 0, 0); pEn.capper = true;
            local.units = {pInf, pEn};
            local.weapon = [](int, int, int d) { return d == 1 ? INF_DMG : 0.0; };

            const BattlefieldKnowledge k = BattlefieldKnowledge::forTest(
                W, H, {makeKnownCap(NEUTRAL_FAC, 0, MP_INF, CAP_RATE_FULL), makeKnownCap(FAR_ENEMY, 1)});
            auto facProp = makeCityFact(NEUTRAL_FAC.x, NEUTRAL_FAC.y, NO_OWNER, true);
            facProp.capturerIndex = 0; facProp.capturePoints = CAP_RATE_FULL;
            facProp.captureRate = CAP_RATE_FULL; facProp.captureTurnsRemaining = 1;
            const std::vector<PropertyFacts> props{
                makeCityFact(OWN_HQ.x, OWN_HQ.y, 0, false, ObjectiveKind::Headquarters), facProp};
            const PropertyStockField field = makeEmptyField(W);

            CandidateBundle cFinish = makePosCand(0, NEUTRAL_FAC, NEUTRAL_FAC, COST_INF);
            cFinish.bundle.components.push_back(captureComponent(CaptureFacts{
                .income = {INCOME_CITY, INCOME_CITY}, .ownerBefore = OwnerSign::Neutral,
                .ownerAfter = OwnerSign::Ours, .turnsUntilOwned = 0}));
            const auto built = buildProb(SESS, {{ID_INF, NEUTRAL_FAC}, {ID_EN, FAR_ENEMY}},
                                         {{0, ID_INF, {makePosCand(0, NEUTRAL_FAC, OWN_HQ, COST_INF), cFinish}}}, {0});
            const ReplyBoard board{.width = W, .height = H, .combat = locPtr};
            std::int64_t work = TEST_WORK;
            local.workLeft = &work;
            const std::array<int, 1> startTeam{0};
            const UnifiedTeamSearchResult res = optimizeUnifiedTeam(
                *built.problem, k, field, props, local, board, startTeam, startTeam, 1, work,
                neutralHqFn(), [](const ReplyPassEvaluation &) { return 0; },
                [](const std::vector<int> &) { return true; });
            expect(res.bestScore.valid && res.bestTeam.size() == 1 && res.bestTeam[0] == 1,
                   "v5.10(d): finishes partial neutral factory capture instead of abandoning onto unthreatened own HQ");
        }

        void testEmptyBlackBoatAvoidsEnemyShoreTile(ExpectFn expect)
        {
            constexpr int W = 10, H = 6, SESS = 5200, ID_BOAT = 5201, ID_INF = 5202, ID_MEGA = 5203;
            constexpr TilePoint BOAT_ORIG{6, 2}, COAST_EXP{4, 3}, OPEN_SAFE{4, 2}, F_INF{1, 3}, E_MEGA{5, 4};
            constexpr double MEGA_VS_BOAT = 110.0, BOAT_HP = 5.0;

            auto landGrid = makeGrid(W, H, [](int x, int y) { return x <= 1 || (x >= 4 && x <= 6 && y >= 4) || (x >= 8 && y <= 2); });
            auto seaGrid = makeGrid(W, H, [&](int x, int y) {
                return landGrid.cost(x, y, EntryDirection::North) < 0 || (x == 1 && y == 3) || (x == 8 && y == 1);
            });
            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & local = *locPtr;
            local.width = W; local.height = H; local.grids = {landGrid, seaGrid};
            auto pBoat = makePawn(ID_BOAT, BOAT_ORIG, MP_BOAT, COST_BLACK_BOAT, false, false, 1, 1);
            pBoat.realHp = BOAT_HP; pBoat.hasNativeWeapon = false; pBoat.transportCapacity = true; pBoat.loadingPlace = 2;
            pBoat.compatiblePassengerKis = {1};
            auto pInf = makePawn(ID_INF, F_INF, MP_INF, COST_INF, false, false, 0, 0); pInf.capper = true;
            local.units = {pBoat, pInf, makePawn(ID_MEGA, E_MEGA, MP_MEGATANK, COST_MEGATANK, true, false, 0, 0)};
            local.weapon = [](int att, int def, int dist) { return (att == 2 && def == 0 && dist == 1) ? MEGA_VS_BOAT : 0.0; };

            KnownUnit kBoat = makeKnown(BOAT_ORIG, 0, MP_BOAT, 1, 1, false, true, false);
            kBoat.hpRounded = static_cast<qint32>(BOAT_HP);
            const BattlefieldKnowledge k = BattlefieldKnowledge::forTest(
                W, H, {kBoat, makeKnownCap(F_INF, 0), makeKnown(E_MEGA, 1, MP_MEGATANK, 1, 1, true, true, false)});
            const std::vector<PropertyFacts> props{makeCityFact(5, 5, 1), makeCityFact(8, 1, NO_OWNER)};
            const PropertyStockField field = makeEmptyField(W);

            const auto built = buildProb(
                SESS, {{ID_BOAT, BOAT_ORIG}, {ID_INF, F_INF}, {ID_MEGA, E_MEGA}},
                {{0, ID_BOAT, {makeHpCand(0, BOAT_ORIG, COAST_EXP, COST_BLACK_BOAT, BOAT_HP),
                               makeHpCand(0, BOAT_ORIG, OPEN_SAFE, COST_BLACK_BOAT, BOAT_HP)}},
                 {1, ID_INF, {makePosCand(1, F_INF, F_INF, COST_INF)}}},
                {NO_STOCK_ROW, 0});
            const ReplyBoard board{.width = W, .height = H, .combat = locPtr};
            std::int64_t work = TEST_WORK;
            auto eval = makeEval(*built.problem, k, field, props, local, board, work);
            const std::array<int, 2> coastChoice{0, 0}, openChoice{1, 0};
            const UnifiedTeamScore sCoast = eval.evaluate(coastChoice), sOpen = eval.evaluate(openChoice);
            expect(sOpen.valid && sCoast.valid && sOpen.worstEconomicValue > sCoast.worstEconomicValue,
                   "v5.10(e): empty Black Boat avoids enemy-shore coastal tile when open water has equal embark ETA");
        }

        void testRevealedDivedSubVisionRetention(ExpectFn expect)
        {
            constexpr int W = 10, H = 6, SESS = 5300, ID_CRUISER = 5301, ID_BSHIP = 5302, ID_SUB = 5303;
            constexpr TilePoint CR_ORIG{5, 4}, CR_VAC{2, 4}, BS_POS{4, 5}, SUB_POS{5, 3};
            constexpr double CR_VS_SUB = 90.0, SUB_VS_BS = 65.0, SUB_HP = 7.0, BS_HP = 4.0;

            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & local = *locPtr;
            local.width = W; local.height = H; local.grids.push_back(makeGrid(W, H));
            auto pBs = makePawn(ID_BSHIP, BS_POS, MP_BSHIP, COST_BSHIP, false, false, 0, 0); pBs.realHp = BS_HP;
            auto pSub = makePawn(ID_SUB, SUB_POS, MP_SHIP, COST_SUB, true, false, 0, 0);
            pSub.realHp = SUB_HP; pSub.isStealthed = true; pSub.canStealth = true;
            local.units = {makePawn(ID_CRUISER, CR_ORIG, MP_SHIP, COST_CRUISER, false, false, 0, 0), pBs, pSub};
            local.weapon = [](int att, int def, int dist) {
                if (dist != 1) return 0.0;
                return (att == 0 && def == 2) ? CR_VS_SUB : ((att == 2 && def == 1) ? SUB_VS_BS : 0.0);
            };
            KnownUnit kBs = makeKnown(BS_POS, 0, MP_BSHIP, BSHIP_MIN_R, BSHIP_MAX_R, true, true, false);
            kBs.hpRounded = static_cast<qint32>(BS_HP);
            KnownUnit kSub = makeKnown(SUB_POS, 1, MP_SHIP, 1, 1, true, true, false);
            kSub.hpRounded = static_cast<qint32>(SUB_HP);
            const BattlefieldKnowledge k = BattlefieldKnowledge::forTest(
                W, H, {makeKnown(CR_ORIG, 0, MP_SHIP, 1, 1, true, true, false), kBs, kSub});
            const std::vector<PropertyFacts> props;
            const PropertyStockField field = makeEmptyField(W);

            const auto built = buildProb(
                SESS, {{ID_CRUISER, CR_ORIG}, {ID_BSHIP, BS_POS}, {ID_SUB, SUB_POS}},
                {{0, ID_CRUISER, {makePosCand(0, CR_ORIG, CR_ORIG, COST_CRUISER), makePosCand(0, CR_ORIG, CR_VAC, COST_CRUISER)}},
                 {1, ID_BSHIP, {makeHpCand(1, BS_POS, BS_POS, COST_BSHIP, BS_HP)}}},
                {NO_STOCK_ROW, NO_STOCK_ROW});
            const ReplyBoard board{.width = W, .height = H, .combat = locPtr};
            std::int64_t work = TEST_WORK;
            auto eval = makeEval(*built.problem, k, field, props, local, board, work);
            const std::array<int, 2> keepChoice{0, 0}, vacateChoice{1, 0};
            const UnifiedTeamScore sKeep = eval.evaluate(keepChoice), sVac = eval.evaluate(vacateChoice);
            expect(sKeep.valid && sVac.valid && sKeep.worstEconomicValue > sVac.worstEconomicValue &&
                       sKeep.forwardCoverage > sVac.forwardCoverage,
                   "v5.10(f): vacating last adjacent spotter of surviving dived Sub loses F1 vision and incurs re-cloak risk");
        }

        void testMoveAndFireIndirectFromTileLookahead(ExpectFn expect)
        {
            constexpr int W = 15, H = 5, SESS = 5400, ID_BS = 5401, ID_EN = 5402;
            constexpr TilePoint BS_OUT{1, 2}, BS_IN{4, 2}, EN_POS{13, 2};
            constexpr double BS_DMG = 95.0, EN_DMG = 5.0;

            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & local = *locPtr;
            local.width = W; local.height = H; local.grids.push_back(makeGrid(W, H));
            local.units = {makePawn(ID_BS, BS_OUT, MP_BSHIP, COST_BSHIP, false, false, 0, 0),
                           makePawn(ID_EN, EN_POS, MP_SHIP, COST_CRUISER, true, false, 0, 0)};
            local.weapon = [](int att, int def, int dist) {
                if (att == 0 && def == 1 && dist >= BSHIP_MIN_R && dist <= BSHIP_MAX_R) return BS_DMG;
                return (att == 1 && def == 0 && dist == 1) ? EN_DMG : 0.0;
            };
            const BattlefieldKnowledge k = BattlefieldKnowledge::forTest(
                W, H, {makeKnown(BS_OUT, 0, MP_BSHIP, BSHIP_MIN_R, BSHIP_MAX_R, true, true, false),
                       makeKnown(EN_POS, 1, MP_SHIP, 1, 1, true, true, false)});
            const std::vector<PropertyFacts> props;
            const PropertyStockField field = makeEmptyField(W);

            const auto built = buildProb(
                SESS, {{ID_BS, BS_OUT}, {ID_EN, EN_POS}},
                {{0, ID_BS, {makePosCand(0, BS_OUT, BS_OUT, COST_BSHIP), makePosCand(0, BS_OUT, BS_IN, COST_BSHIP)}}},
                {NO_STOCK_ROW});
            const ReplyBoard board{.width = W, .height = H, .combat = locPtr};
            std::int64_t work = TEST_WORK;
            auto eval = makeEval(*built.problem, k, field, props, local, board, work);
            const std::array<int, 1> outChoice{0}, inChoice{1};
            const UnifiedTeamScore sOut = eval.evaluate(outChoice), sIn = eval.evaluate(inChoice);
            expect(sIn.valid && sOut.valid && sIn.forwardCoverage > sOut.forwardCoverage && sIn.forwardCoverage > 0,
                   "v5.10(g): repositioning move-and-fire indirect gets O(1) T+1 from-tile lookahead against faster fleeing enemy");
        }

        void testSurplusCapperProactiveStrikeWithFinishingAlly(ExpectFn expect)
        {
            constexpr int W = 10, H = 6, SESS = 5500, ID_LDR = 5501, ID_39 = 5502, ID_71 = 5503, ID_MECH = 5504;
            constexpr TilePoint LDR_POS{4, 2}, A39_POS{2, 2}, I71_POS{1, 2}, I71_FIRE{1, 1}, MECH_POS{1, 0};
            constexpr double MECH_HP = 5.0, INF_VS_MECH = 48.0, MECH_VS_INF = 65.0, MECH_CTR = 5.0;
            constexpr int MECH_DMG_STEPS = 5;

            auto landGrid = makeGrid(W, H, [](int x, int) { return (x >= 1 && x <= 3) || x >= 7; });
            auto seaGrid = makeGrid(W, H, [](int x, int y) {
                return (x >= 4 && x <= 6) || (x == 3 && y == 2) || (x == 7 && y == 2);
            });
            auto locPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & local = *locPtr;
            local.width = W; local.height = H; local.grids = {landGrid, seaGrid};
            auto pLdr = makePawn(ID_LDR, LDR_POS, MP_SHIP, COST_LANDER, false, false, 1, 1);
            pLdr.hasNativeWeapon = false; pLdr.transportCapacity = true; pLdr.loadingPlace = 1; pLdr.compatiblePassengerKis = {1, 2};
            auto p39 = makePawn(ID_39, A39_POS, MP_INF, COST_INF, false, false, 0, 0); p39.capper = true;
            auto p71 = makePawn(ID_71, I71_POS, MP_INF, COST_INF, false, false, 0, 0); p71.capper = true;
            auto pMech = makePawn(ID_MECH, MECH_POS, 2, COST_MECH, true, false, 0, 0); pMech.realHp = MECH_HP; pMech.capper = true;
            local.units = {pLdr, p39, p71, pMech};
            local.weapon = [](int att, int def, int dist) {
                if (dist != 1) return 0.0;
                return ((att == 1 || att == 2) && def == 3) ? INF_VS_MECH : ((att == 3 && (def == 1 || def == 2)) ? MECH_VS_INF : 0.0);
            };
            local.ownFire = [=](int att, TilePoint from, int def, double, double, std::array<int, 2>) -> OwnFireReport {
                return (att == 2 && def == 3 && manhattanDistance(from, MECH_POS) == 1)
                    ? OwnFireReport{.damage = INF_VS_MECH, .counter = MECH_CTR, .weapon = 0, .counterWeapon = 0}
                    : OwnFireReport{};
            };
            const BattlefieldKnowledge k = BattlefieldKnowledge::forTest(
                W, H, {makeKnown(LDR_POS, 0, MP_SHIP, 1, 1, false, true, false),
                       makeKnownCap(A39_POS, 0, MP_INF, CAP_RATE_FULL), makeKnownCap(I71_POS, 0),
                       makeKnownCap(MECH_POS, 1, 2, 0, static_cast<int>(MECH_HP))});
            auto a39Prop = makeCityFact(A39_POS.x, A39_POS.y, NO_OWNER);
            a39Prop.capturerIndex = 1; a39Prop.capturePoints = CAP_RATE_FULL;
            a39Prop.captureRate = CAP_RATE_FULL; a39Prop.captureTurnsRemaining = 1;
            const std::vector<PropertyFacts> props{a39Prop, makeCityFact(7, 2, NO_OWNER)};
            const PropertyStockField field = makeEmptyField(W);

            CandidateBundle c39Cap = makePosCand(1, A39_POS, A39_POS, COST_INF);
            c39Cap.bundle.components.push_back(captureComponent(CaptureFacts{
                .income = {INCOME_CITY, INCOME_CITY}, .ownerBefore = OwnerSign::Neutral,
                .ownerAfter = OwnerSign::Ours, .turnsUntilOwned = 0}));
            CandidateBundle c71Fire = makeHpCand(
                2, I71_POS, I71_FIRE, COST_INF, static_cast<double>(UNIT_HP_STEPS),
                {ReplyShooterFacts{.shooterIndex = 3, .tile = MECH_POS, .dayStartHpSteps = static_cast<int>(MECH_HP),
                                   .distance = 1, .live = true, .direct = true, .firingTiles = {MECH_POS}, .cost = COST_MECH}},
                MECH_VS_INF);
            c71Fire.bundle.components.push_back(fireComponent(FireFacts{
                .targetUnitId = 3, .targetTile = MECH_POS, .targetReplacementCost = COST_MECH,
                .targetHpSteps = static_cast<int>(MECH_HP), .damageSteps = MECH_DMG_STEPS, .counterSteps = 1,
                .targetRealHp = MECH_HP, .isolated = {.damage = INF_VS_MECH, .counter = MECH_CTR, .weapon = 0, .counterWeapon = 0}}));

            const auto built = buildProb(
                SESS, {{ID_LDR, LDR_POS}, {ID_39, A39_POS}, {ID_71, I71_POS}, {ID_MECH, MECH_POS}},
                {{0, ID_LDR, {makePosCand(0, LDR_POS, LDR_POS, COST_LANDER)}},
                 {1, ID_39, {c39Cap}},
                 {2, ID_71, {makePosCand(2, I71_POS, I71_POS, COST_INF), c71Fire}}},
                {NO_STOCK_ROW, NO_STOCK_ROW, NO_STOCK_ROW});
            const ReplyBoard board{.width = W, .height = H, .combat = locPtr};
            std::int64_t work = TEST_WORK;
            auto eval = makeEval(*built.problem, k, field, props, local, board, work);
            const std::array<int, 3> waitChoice{0, 0, 0}, fireChoice{0, 0, 1};
            const UnifiedTeamScore sWait = eval.evaluate(waitChoice), sFire = eval.evaluate(fireChoice);
            expect(sFire.valid && sWait.valid && sFire.transportValue > 0 && sFire.worstEconomicValue > sWait.worstEconomicValue,
                   "v5.10(h): surplus capper takes positive-material proactive strike when ally finishes capture at remTurns=0");
        }
    } // namespace

    void run(ExpectFn expect)
    {
        testSiteCaptureProductionSurplus(expect);
        testSameTurnBlackBoatAndInfantryCoPurchase(expect);
        testNoStrandedCrossIslandRecon(expect);
        testPartialCaptureProtectedOverUnthreatenedOwnHq(expect);
        testEmptyBlackBoatAvoidsEnemyShoreTile(expect);
        testRevealedDivedSubVisionRetention(expect);
        testMoveAndFireIndirectFromTileLookahead(expect);
        testSurplusCapperProactiveStrikeWithFinishingAlly(expect);
    }
} // namespace V510RegressionTests
