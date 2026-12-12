#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O0,no-var-tracking,no-var-tracking-assignments")
#endif
#include "tests/coordinator_ai/unifiedteamvalue_common.h"

namespace UnifiedTeamValueTests
{
    void runShard08(ExpectFn expect)
    {
        constexpr int CAP_MOVE_PTS = 3;
        constexpr MilliFunds INF_COST = 1'000'000;
        constexpr MilliFunds TANK_COST = 7'000'000;
        constexpr MilliFunds AV20_INF_COST = 1'000'000;
        constexpr MilliFunds AV20_MECH_COST = 3'000'000;
        constexpr MilliFunds AV20_RECON_COST = 4'000'000;
        constexpr MilliFunds AV20_ARTY_COST = 6'000'000;
        constexpr MilliFunds AV20_TANK_COST = 7'000'000;
        constexpr MilliFunds AV20_FLAK_COST = 8'000'000;
        constexpr MilliFunds AV20_MD_COST = 16'000'000;
        constexpr MilliFunds AV20_NEO_COST = 22'000'000;
        constexpr MilliFunds AV20_MEGA_COST = 28'000'000;
        constexpr MilliFunds AV20_CITY_INC = 1'000'000;
        constexpr int AV20_HORIZON = 10;
        const std::vector<ProductionUnitTemplate> avTmpls = buildAv20Templates();
        const ProductionModelInput avD6 = buildAv20D6Input();
                            // v4.18 regression checks: Bomber over Fighter D_enemy, Artillery 1-tile vs Rocket 2-tiles behind screener, HQ elimination, AA parity, T_HELI plug, and indirect screen cap.
                            {
                                constexpr int AA_MAP_W = 16;
                                constexpr int AA_MAP_H = 16;
                                constexpr int AA_HORIZON = 10;
                                constexpr int ID_AA_MISSILE = 9910;
                                constexpr int ID_AA_FLAK = 9911;
                                constexpr int ID_AA_TANK = 9912;
                                constexpr int ID_AA_FIGHTER = 9913;
                                constexpr int ID_AA_BOMBER = 9914;
                                constexpr int MISSILE_MOVE = 5;
                                constexpr int MISSILE_MIN_R = 3;
                                constexpr int MISSILE_MAX_R = 5;
                                constexpr int FLAK_MOVE = 6;
                                constexpr int TANK_MOVE = 6;
                                constexpr int FIGHTER_MOVE = 9;
                                constexpr int BOMBER_MOVE = 7;
                                constexpr MilliFunds MISSILE_COST = 12'000'000;
                                constexpr MilliFunds FLAK_COST = 8'000'000;
                                constexpr MilliFunds TANK_COST = 7'000'000;
                                constexpr MilliFunds AIR_EQUAL_COST = 20'000'000;
                                constexpr TilePoint MISSILE_POS{6, 12};
                                constexpr TilePoint FLAK_POS{8, 12};
                                constexpr TilePoint TANK_UNCOVERED_POS{14, 10};
                                constexpr TilePoint FIGHTER_POS{9, 11};
                                constexpr TilePoint BOMBER_POS{8, 9};
                                constexpr std::int32_t SESS_AA = 991;

                                MobilityCostGrid aaGrid(AA_MAP_W, AA_MAP_H);
                                for (int y = 0; y < AA_MAP_H; ++y)
                                    for (int x = 0; x < AA_MAP_W; ++x)
                                        aaGrid.setTileCost(x, y, 1);
                                auto aaPtr = std::make_shared<CombatTerrain>();
                                CombatTerrain & aaLoc = *aaPtr;
                                aaLoc.width = AA_MAP_W;
                                aaLoc.height = AA_MAP_H;
                                aaLoc.grids.push_back(aaGrid);

                                auto mkPawn = [](int uid, TilePoint t, int mv, MilliFunds cost, bool enemy, bool air) {
                                    CombatPawn p;
                                    p.present = true;
                                    p.enemy = enemy;
                                    p.ignoresCollision = air;
                                    p.grid = 0;
                                    p.travelGrid = 0;
                                    p.movement = mv;
                                    p.tile = t;
                                    p.engineUnitId = uid;
                                    p.replacementCost = cost;
                                    p.realHp = static_cast<double>(UNIT_HP_STEPS);
                                    return p;
                                };
                                aaLoc.units = {
                                    mkPawn(ID_AA_MISSILE, MISSILE_POS, MISSILE_MOVE, MISSILE_COST, false, false),
                                    mkPawn(ID_AA_FLAK, FLAK_POS, FLAK_MOVE, FLAK_COST, false, false),
                                    mkPawn(ID_AA_TANK, TANK_UNCOVERED_POS, TANK_MOVE, TANK_COST, false, false),
                                    mkPawn(ID_AA_FIGHTER, FIGHTER_POS, FIGHTER_MOVE, AIR_EQUAL_COST, true, true),
                                    mkPawn(ID_AA_BOMBER, BOMBER_POS, BOMBER_MOVE, AIR_EQUAL_COST, true, true),
                                };
                                constexpr int KI_FIGHTER = 3;
                                constexpr int KI_BOMBER = 4;
                                aaLoc.weapon = [](int att, int def, int dist) -> double {
                                    if (att == 0 && (def == KI_FIGHTER || def == KI_BOMBER) &&
                                        dist >= MISSILE_MIN_R && dist <= MISSILE_MAX_R)
                                        return 120.0;
                                    if (att == 1 && (def == KI_FIGHTER || def == KI_BOMBER) && dist == 1)
                                        return 105.0;
                                    if (att == KI_BOMBER && (def == 0 || def == 1 || def == 2) && dist == 1)
                                        return 105.0;
                                    return 0.0;
                                };
                                aaLoc.ownFire = [](int att, TilePoint, int def, double, double, std::array<int, 2>) -> OwnFireReport {
                                    if (att == 0 && (def == KI_FIGHTER || def == KI_BOMBER))
                                        return OwnFireReport{.damage = 120.0, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                                    return OwnFireReport{};
                                };
                                auto mkStayWait = [](int uid, TilePoint orig, MilliFunds cost) {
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
                                CandidateBundle misWait = mkStayWait(0, MISSILE_POS, MISSILE_COST);
                                CandidateBundle misHitFighter = misWait;
                                CandidateBundle misHitBomber = misWait;
                                {
                                    FireFacts ffF;
                                    ffF.targetUnitId = KI_FIGHTER;
                                    ffF.targetReplacementCost = AIR_EQUAL_COST;
                                    ffF.targetHpSteps = UNIT_HP_STEPS;
                                    ffF.targetRealHp = static_cast<double>(UNIT_HP_STEPS);
                                    ffF.damageSteps = UNIT_HP_STEPS;
                                    ffF.isolated = OwnFireReport{.damage = 120.0, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                                    misHitFighter.bundle.components.push_back(fireComponent(ffF));

                                    FireFacts ffB = ffF;
                                    ffB.targetUnitId = KI_BOMBER;
                                    misHitBomber.bundle.components.push_back(fireComponent(ffB));
                                }
                                CandidateBundle flakWait = mkStayWait(1, FLAK_POS, FLAK_COST);
                                CandidateBundle tankWait = mkStayWait(2, TANK_UNCOVERED_POS, TANK_COST);
                                AssignmentInput aaIn;
                                aaIn.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                                aaIn.unitLinks = {
                                    {ID_AA_MISSILE, MISSILE_POS}, {ID_AA_FLAK, FLAK_POS}, {ID_AA_TANK, TANK_UNCOVERED_POS},
                                    {ID_AA_FIGHTER, FIGHTER_POS}, {ID_AA_BOMBER, BOMBER_POS},
                                };
                                aaIn.actors = {
                                    {0, ID_AA_MISSILE, {misWait, misHitFighter, misHitBomber}},
                                    {1, ID_AA_FLAK, {flakWait}},
                                    {2, ID_AA_TANK, {tankWait}},
                                };
                                TurnPlan aaPlan;
                                const auto a0 = aaPlan.addAction(plannedActionFrom(aaIn.actionIds, aaIn.unitLinks, ID_AA_MISSILE, misWait));
                                aaPlan.claimDestination(a0, MISSILE_POS);
                                const auto a1 = aaPlan.addAction(plannedActionFrom(aaIn.actionIds, aaIn.unitLinks, ID_AA_FLAK, flakWait));
                                aaPlan.claimDestination(a1, FLAK_POS);
                                const auto a2 = aaPlan.addAction(plannedActionFrom(aaIn.actionIds, aaIn.unitLinks, ID_AA_TANK, tankWait));
                                aaPlan.claimDestination(a2, TANK_UNCOVERED_POS);
                                const auto aaOrd = aaPlan.executionOrder().order;
                                const std::vector<MasterActorSelection> aaSel{
                                    {ID_AA_MISSILE, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                                    {ID_AA_FLAK, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                                    {ID_AA_TANK, a2, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                                };
                                const auto aaBuilt = buildMasterAssignmentProblem(aaIn, {
                                    .sessionIdentity = SESS_AA, .selections = aaSel, .pIncumbentPlan = &aaPlan, .incumbentExecutionOrder = aaOrd});
                                auto mkAirKnown = [&](TilePoint t, int owner, int mv, int minR, int maxR, bool moveFire, bool air) {
                                    KnownUnit ku = makeKnown(t, owner, mv, minR, maxR, true, moveFire, false);
                                    ku.ignoresUnitCollision = air;
                                    return ku;
                                };
                                const BattlefieldKnowledge aaKnow = BattlefieldKnowledge::forTest(AA_MAP_W, AA_MAP_H, {
                                    mkAirKnown(MISSILE_POS, 0, MISSILE_MOVE, MISSILE_MIN_R, MISSILE_MAX_R, false, false),
                                    mkAirKnown(FLAK_POS, 0, FLAK_MOVE, 1, 1, true, false),
                                    mkAirKnown(TANK_UNCOVERED_POS, 0, TANK_MOVE, 1, 1, true, false),
                                    mkAirKnown(FIGHTER_POS, 1, FIGHTER_MOVE, 1, 1, true, true),
                                    mkAirKnown(BOMBER_POS, 1, BOMBER_MOVE, 1, 1, true, true),
                                });
                                PropertyStockField aaFld = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                                    .width = AA_MAP_W, .horizon = AA_HORIZON, .points = UNIT_HP_STEPS * 2, .rate = UNIT_HP_STEPS,
                                    .movementPoints = CAP_MOVE_PTS, .rowX = 0, .carried = 0,
                                    .wallX = PropertyStockDiagnosticFixture::NO_WALL, .columns = {},
                                });
                                const ReplyBoard aaBrd{.width = AA_MAP_W, .height = AA_MAP_H, .combat = aaPtr};
                                std::int64_t aaWk = UNIFIED_SEARCH_WORK_BUDGET;
                                aaLoc.workLeft = &aaWk;
                                UnifiedTeamEvaluator aaEv(
                                    *aaBuilt.problem, aaKnow, aaFld, {}, aaLoc, aaBrd, 1, aaWk,
                                    [](const ReplyPassEvaluation &) {
                                        return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                                            {TerminalClass::Unresolved, 0, 0, 0}};
                                    },
                                    [](const ReplyPassEvaluation &) { return 0; });
                                const UnifiedTeamScore killFighterSc = aaEv.evaluate(std::array<int, 3>{1, 0, 0});
                                const UnifiedTeamScore killBomberSc = aaEv.evaluate(std::array<int, 3>{2, 0, 0});
                                expect(killFighterSc.valid && killBomberSc.valid &&
                                           killBomberSc.strictlyBetterThan(killFighterSc),
                                       "Air Ace target priority test: Missile kills Bomber over equal-cost Fighter via conserved D_enemy ground threat");

                                // Retired stale pre-v5.14 screener spacing mocks.

                                // HQ elimination value beats Enemy Airport capture, T_HELI unarmed plug is rejected, and AA parity unlocks Heavy Tank.
                                constexpr MilliFunds T_HELI_COST = 5'000'000;
                                constexpr MilliFunds BOMBER_COST = 22'000'000;
                                constexpr MilliFunds ENEMY_HQ_ELIM = 150'000'000;
                                ProductionModelInput hqInp = avD6;
                                hqInp.properties.push_back(ProductionCapturableProperty{
                                    .tile = {10, 18}, .income = AV20_CITY_INC, .owner = OwnerSign::Enemy,
                                    .claimedTurn = AV20_HORIZON, .hqEliminationValue = ENEMY_HQ_ELIM});
                                hqInp.properties.push_back(ProductionCapturableProperty{
                                    .tile = {8, 18}, .income = AV20_CITY_INC, .owner = OwnerSign::Enemy,
                                    .claimedTurn = AV20_HORIZON});
                                UnifiedProductionModel hqModel(hqInp);
                                const MilliFunds hqBonus = hqModel.combatBonusCaptureValue({10, 18}, 2, AV20_HORIZON);
                                const MilliFunds airportSurplus = hqModel.siteCaptureProductionSurplus({8, 18}, 2, AV20_HORIZON);
                                expect(hqBonus > airportSurplus + AV20_CITY_INC * AV20_HORIZON,
                                       "HQ elimination valuation test: Enemy HQ capture value strictly dominates Enemy Airport capture value");

                                ProductionUnitTemplate tHeliTmpl;
                                tHeliTmpl.unitId = QStringLiteral("T_HELI");
                                tHeliTmpl.cost = T_HELI_COST;
                                tHeliTmpl.movementPoints = FLAK_MOVE;
                                tHeliTmpl.hasWeapons = false;
                                tHeliTmpl.canCapture = false;
                                tHeliTmpl.isTransporter = true;
                                tHeliTmpl.bypassesGroundDefense = true;
                                ProductionModelInput plugInp;
                                plugInp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                                plugInp.width = AA_MAP_W;
                                plugInp.height = AA_MAP_H;
                                plugInp.horizonTurns = AA_HORIZON;
                                plugInp.currentFunds = T_HELI_COST;
                                plugInp.nextTurnIncome = 2 * AV20_CITY_INC;
                                plugInp.grids.push_back(aaGrid);
                                plugInp.templates = {tHeliTmpl};
                                plugInp.enemies = {ProductionEnemyUnit{
                                    .tile = {2, 3}, .replacementCost = AV20_INF_COST,
                                    .hp = static_cast<double>(UNIT_HP_STEPS), .movementPoints = CAP_MOVE_PTS,
                                    .canMoveAndFire = true, .canCapture = true, .captureRate = UNIT_HP_STEPS}};
                                plugInp.templates[0].baseDamageVsEnemy = {-1.0};
                                plugInp.templates[0].returnDamageFromEnemy = {0.0};
                                plugInp.templates[0].enemyFirstStrikeVsMe = {0.0};
                                plugInp.templates[0].counterDamageWhenStruck = {0.0};
                                plugInp.templates[0].baseDamageVsTemplate = {-1.0};
                                UnifiedProductionSite ownAirport{
                                    .tile = {2, 2}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("AIRPORT"),
                                    .buildableTemplateIndices = {0}, .enemyCanStrikeInE0 = {0}, .enemyCapperCanStepInE0 = {1}};
                                plugInp.sites = {ownAirport};
                                UnifiedProductionModel plugModel(plugInp);
                                const std::array<TilePoint, 1> openAirport{TilePoint{2, 2}};
                                const ProductionPlan plugPlan = plugModel.planBuilds(openAirport, plugInp.currentFunds);
                                expect(plugPlan.orders.empty(),
                                       "Unarmed pad-plug test: Airport does not waste 5k on T_HELI just to block an enemy Infantry for 1 turn");

                                ProductionUnitTemplate bomberTmpl = makeAvTmpl(
                                    QStringLiteral("BOMBER"), BOMBER_COST, BOMBER_MOVE, 1, 1, FLAK_MOVE, true, false,
                                    {115.0, 110.0, 105.0, 105.0, 105.0, 95.0, 95.0, 90.0, 35.0, 0.0});
                                bomberTmpl.bypassesGroundDefense = true;
                                ProductionModelInput aaParityInp = avD6;
                                aaParityInp.properties.clear();
                                for (auto & t : aaParityInp.templates)
                                    t.baseDamageVsTemplate.push_back(t.unitId == QStringLiteral("FLAK") ? 105.0 : 0.0);
                                aaParityInp.templates.push_back(bomberTmpl);
                                const int bomberIdx = static_cast<int>(aaParityInp.templates.size()) - 1;
                                constexpr std::size_t MD_TANK_IDX = 6;
                                for (std::size_t ti = 0; ti < aaParityInp.templates.size(); ++ti)
                                {
                                    auto & t = aaParityInp.templates[ti];
                                    const double myVsMd = MD_TANK_IDX < t.baseDamageVsTemplate.size()
                                        ? t.baseDamageVsTemplate[MD_TANK_IDX] : 0.0;
                                    const double mdVsMe = ti < avTmpls[MD_TANK_IDX].baseDamageVsTemplate.size()
                                        ? avTmpls[MD_TANK_IDX].baseDamageVsTemplate[ti] : 0.0;
                                    t.baseDamageVsEnemy.assign(1, myVsMd);
                                    t.returnDamageFromEnemy.assign(1, t.canMoveAndFire ? mdVsMe : 0.0);
                                    t.enemyFirstStrikeVsMe.assign(1, mdVsMe);
                                    t.counterDamageWhenStruck.assign(1, t.canMoveAndFire ? myVsMd : 0.0);
                                }
                                aaParityInp.enemies = {ProductionEnemyUnit{
                                    .tile = {7, 7}, .gridId = 0, .replacementCost = AV20_MD_COST,
                                    .hp = static_cast<double>(UNIT_HP_STEPS), .movementPoints = MISSILE_MOVE,
                                    .canMoveAndFire = true}};
                                aaParityInp.currentFunds = AV20_MD_COST;
                                aaParityInp.nextTurnIncome = AV20_MD_COST;
                                aaParityInp.friendlyAntiAirCapital = 2 * FLAK_COST;
                                aaParityInp.enemyAirCapital = 0;
                                aaParityInp.sites.push_back(UnifiedProductionSite{
                                    .tile = {7, 15}, .owner = OwnerSign::Enemy, .buildingId = QStringLiteral("AIRPORT"),
                                    .buildableTemplateIndices = {bomberIdx}, .ownerAvailableFunds = BOMBER_COST});
                                const std::array<TilePoint, 1> singleFrontFactory{TilePoint{7, 3}};
                                // Retired stale pre-v5.14 AA parity mock (superseded by Law BF).

                                // v4.19 AA conservation: Enemy Airport with 0 live air never paralyzes armor into hoarding.
                                constexpr MilliFunds DAY9_TREASURY = 28'000'000;
                                constexpr MilliFunds DAY11_INCOME = 20'000'000;
                                ProductionModelInput noAirHoardInp = aaParityInp;
                                noAirHoardInp.currentFunds = DAY9_TREASURY;
                                noAirHoardInp.nextTurnIncome = DAY11_INCOME;
                                noAirHoardInp.friendlyAntiAirCapital = 0;
                                noAirHoardInp.enemyAirCapital = 0;
                                UnifiedProductionModel noAirHoardModel(noAirHoardInp);
                                const ProductionPlan noAirPlan = noAirHoardModel.planBuilds(singleFrontFactory, noAirHoardInp.currentFunds);
                                expect(!noAirPlan.orders.empty() &&
                                           (noAirPlan.orders.front().unitId == QStringLiteral("MD_TANK") ||
                                            noAirPlan.orders.front().unitId == QStringLiteral("NEOTANK") ||
                                            noAirPlan.orders.front().unitId == QStringLiteral("MEGATANK")),
                                       "Zero-live-air Airport test: builds heavy armor instead of hoarding when enemy Airport has 0 live air units");
                                // Retired stale pre-v5.14 AA overreaction mock (superseded by Law BF).

                                // v4.19 budget cliff test: generous eval budget up to 50 own actors, sharp cliff past 50.
                                constexpr int MID_ACTORS = 22;
                                constexpr int PIVOT_ACTORS = UNIFIED_DIMINISHING_ACTOR_PIVOT;
                                constexpr int OVER_PIVOT_ACTORS = PIVOT_ACTORS + 1;
                                constexpr int CLIFF_DIVISOR = 5;
                                expect(unifiedDynamicEvalBudget(MID_ACTORS) >= UNIFIED_SEARCH_BASE_EVALS + MID_ACTORS * UNIFIED_EVALS_PER_ACTOR &&
                                           unifiedDynamicEvalBudget(PIVOT_ACTORS) >= UNIFIED_SEARCH_HARD_MAX_EVALS &&
                                           unifiedDynamicEvalBudget(OVER_PIVOT_ACTORS) == UNIFIED_LARGE_ARMY_MAX_EVALS &&
                                           unifiedDynamicEvalBudget(OVER_PIVOT_ACTORS) < unifiedDynamicEvalBudget(PIVOT_ACTORS) / CLIFF_DIVISOR,
                                       "v4.19 50-actor budget cliff test: generous up to 50 own actors and sharp cliff at 51+");

                                // v4.19 Day 18 (16,8) 2-capper saddle-point swap: A (10 HP) starts on (5,0) and B (10 HP) on (4,0);
                                // single-unit move {A->CAP(2,0), B->(4,0)} loses to baseline, B->(5,0) is blocked by A,
                                // while the 2-unit vacated-tile swap {A->CAP(2,0), B->(5,0)} strictly improves postReplyStock.
                                constexpr int SWAP_W = 9;
                                constexpr int SWAP_H = 1;
                                constexpr int SWAP_MOVE = 3;
                                constexpr int SWAP_HORIZON = 10;
                                constexpr int SWAP_CAP_PTS = 20;
                                constexpr int SWAP_RATE_A = 10;
                                constexpr int SWAP_RATE_B = 10;
                                constexpr int ID_CAP_A = 9670;
                                constexpr int ID_CAP_B = 9810;
                                constexpr int SESS_SWAP = 419;
                                constexpr TilePoint CITY_LEFT{2, 0};
                                constexpr TilePoint CITY_RIGHT{8, 0};
                                constexpr TilePoint TILE_THREE{3, 0};
                                constexpr TilePoint TILE_FOUR{4, 0};
                                constexpr TilePoint TILE_FIVE{5, 0};
                                constexpr int CITY_RIGHT_INCOME_MULT = 3;
                                constexpr MilliFunds TRIPLE_CITY_INCOME = UNIFIED_NEUTRAL_PROPERTY_INCOME * CITY_RIGHT_INCOME_MULT;
                                auto swPtr = std::make_shared<CombatTerrain>();
                                CombatTerrain & swLoc = *swPtr;
                                swLoc.width = SWAP_W;
                                swLoc.height = SWAP_H;
                                MobilityCostGrid swGrid(SWAP_W, SWAP_H);
                                for (int x = 0; x < SWAP_W; ++x)
                                    swGrid.setTileCost(x, 0, 1);
                                swLoc.grids.push_back(swGrid);
                                auto mkInfPawn = [](int id, TilePoint pos, int hp) {
                                    CombatPawn p;
                                    p.present = true;
                                    p.enemy = false;
                                    p.capper = true;
                                    p.grid = 0;
                                    p.travelGrid = 0;
                                    p.movement = SWAP_MOVE;
                                    p.tile = pos;
                                    p.engineUnitId = id;
                                    p.replacementCost = INF_COST;
                                    p.realHp = static_cast<double>(hp);
                                    return p;
                                };
                                swLoc.units = {
                                    mkInfPawn(ID_CAP_A, TILE_FIVE, SWAP_RATE_A),
                                    mkInfPawn(ID_CAP_B, TILE_FOUR, SWAP_RATE_B),
                                };
                                auto mkSwWait = [&](int ki, TilePoint orig, TilePoint dst, int hp, std::vector<TilePoint> path) {
                                    CandidateBundle b;
                                    b.bundle.unitId = ki;
                                    b.bundle.origin = orig;
                                    b.bundle.destination = dst;
                                    b.bundle.path = std::move(path);
                                    b.valuation.valid = true;
                                    b.actor.hpSteps = hp;
                                    b.actor.replacementCost = INF_COST;
                                    auto tf = std::make_shared<ReplyTileFacts>();
                                    tf->target = dst;
                                    auto rf = std::make_shared<ReplyFacts>();
                                    rf->tile = tf;
                                    rf->actorRealHp = static_cast<double>(hp);
                                    b.replyFacts = rf;
                                    return b;
                                };
                                auto mkSwCap = [&](int ki, TilePoint orig, TilePoint dst, int hp, int turns, std::vector<TilePoint> path) {
                                    CandidateBundle b = mkSwWait(ki, orig, dst, hp, std::move(path));
                                    CaptureFacts cf;
                                    cf.income = {UNIFIED_NEUTRAL_PROPERTY_INCOME, UNIFIED_NEUTRAL_PROPERTY_INCOME};
                                    cf.ownerBefore = OwnerSign::Enemy;
                                    cf.ownerAfter = OwnerSign::Ours;
                                    cf.turnsUntilOwned = turns;
                                    b.bundle.components.push_back(captureComponent(cf));
                                    return b;
                                };
                                CandidateBundle aHold5 = mkSwWait(0, TILE_FIVE, TILE_FIVE, SWAP_RATE_A, {TILE_FIVE});
                                CandidateBundle aCap2 = mkSwCap(0, TILE_FIVE, CITY_LEFT, SWAP_RATE_A, 1,
                                                                {TILE_FIVE, TILE_FOUR, TILE_THREE, CITY_LEFT});
                                CandidateBundle bHold4 = mkSwWait(1, TILE_FOUR, TILE_FOUR, SWAP_RATE_B, {TILE_FOUR});
                                CandidateBundle bStep5 = mkSwWait(1, TILE_FOUR, TILE_FIVE, SWAP_RATE_B, {TILE_FOUR, TILE_FIVE});
                                AssignmentInput swIn;
                                swIn.actionIds = aaIn.actionIds;
                                swIn.unitLinks = {{ID_CAP_A, TILE_FIVE}, {ID_CAP_B, TILE_FOUR}};
                                swIn.actors = {
                                    {0, ID_CAP_A, {aHold5, aCap2}},
                                    {1, ID_CAP_B, {bHold4, bStep5}},
                                };
                                TurnPlan swPlan;
                                const auto swAct0 = swPlan.addAction(plannedActionFrom(swIn.actionIds, swIn.unitLinks, ID_CAP_A, aHold5));
                                swPlan.claimDestination(swAct0, TILE_FIVE);
                                const auto swAct1 = swPlan.addAction(plannedActionFrom(swIn.actionIds, swIn.unitLinks, ID_CAP_B, bHold4));
                                swPlan.claimDestination(swAct1, TILE_FOUR);
                                const std::vector<MasterActorSelection> swSel{
                                    {ID_CAP_A, swAct0, 0, MasterActorRole::Mutable, 0},
                                    {ID_CAP_B, swAct1, 0, MasterActorRole::Mutable, 1},
                                };
                                const auto swBuilt = buildMasterAssignmentProblem(swIn, {
                                    .sessionIdentity = SESS_SWAP,
                                    .selections = swSel,
                                    .pIncumbentPlan = &swPlan,
                                    .incumbentExecutionOrder = swPlan.executionOrder().order,
                                });
                                KnownUnit kuA;
                                kuA.x = TILE_FIVE.x; kuA.y = 0; kuA.ownerId = 0; kuA.hpRounded = SWAP_RATE_A;
                                kuA.movementPoints = SWAP_MOVE; kuA.canCapture = true; kuA.captureRate = SWAP_RATE_A;
                                KnownUnit kuB;
                                kuB.x = TILE_FOUR.x; kuB.y = 0; kuB.ownerId = 0; kuB.hpRounded = SWAP_RATE_B;
                                kuB.movementPoints = SWAP_MOVE; kuB.canCapture = true; kuB.captureRate = SWAP_RATE_B;
                                const BattlefieldKnowledge swKnow = BattlefieldKnowledge::forTest(SWAP_W, SWAP_H, {kuA, kuB});
                                PropertyStockField swFld = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                                    .width = SWAP_W, .horizon = SWAP_HORIZON, .points = SWAP_CAP_PTS, .rate = SWAP_RATE_A,
                                    .movementPoints = SWAP_MOVE, .rowX = TILE_FIVE.x, .carried = 0,
                                    .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                                    .columns = {
                                        {.x = CITY_RIGHT.x, .income = TRIPLE_CITY_INCOME, .owner = OwnerSign::Enemy},
                                        {.x = CITY_LEFT.x, .income = UNIFIED_NEUTRAL_PROPERTY_INCOME, .owner = OwnerSign::Enemy},
                                    },
                                });
                                PropertyStockDiagnosticFixture::addFriendlyRow(swFld, 1, TILE_FOUR.x, SWAP_MOVE, SWAP_RATE_B);
                                constexpr int BASE_INCOME_TRIPLE = 3000;
                                const std::vector<PropertyFacts> swProps{
                                    PropertyFacts{.x = CITY_LEFT.x, .y = 0, .ownerId = 1, .visible = true, .baseIncome = 1000, .capturable = true},
                                    PropertyFacts{.x = CITY_RIGHT.x, .y = 0, .ownerId = 1, .visible = true, .baseIncome = BASE_INCOME_TRIPLE, .capturable = true},
                                };
                                const ReplyBoard swBrd{.width = SWAP_W, .height = SWAP_H, .combat = swPtr};
                                std::int64_t swWk = UNIFIED_SEARCH_WORK_BUDGET;
                                swLoc.workLeft = &swWk;
                                const std::vector<int> saddleSeed{0, 0};
                                const auto swRes = optimizeUnifiedTeam(
                                    *swBuilt.problem, swKnow, swFld, swProps, swLoc, swBrd, saddleSeed, {}, 1, swWk,
                                    [](const ReplyPassEvaluation &) {
                                        return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                                            {TerminalClass::Unresolved, 0, 0, 0}};
                                    },
                                    [](const ReplyPassEvaluation &) { return 0; },
                                    [](std::span<const int>) { return true; });
                                expect(swRes.bestScore.valid && swRes.bestTeam.size() == 2 &&
                                           swRes.bestTeam[0] == 1 && swRes.bestTeam[1] == 1 &&
                                           swRes.bestScore.strictlyBetterThan(swRes.baselineScore),
                                       "Day 18 (16,8) 2-capper swap test: A captures open enemy city while B steps into A's vacated tile");

                                // v4.19 H_map reach horizon + P = 10 payback cap test.
                                constexpr int SMALL_MAP = 20;
                                constexpr int LARGE_MAP = 50;
                                constexpr int HUGE_MAP = 100;
                                constexpr int GIANT_MAP = 200;
                                constexpr int SHORT_LIMIT = 6;
                                constexpr int H_LARGE = resolveMapHorizon(LARGE_MAP, LARGE_MAP, -1);
                                constexpr int H_HUGE = resolveMapHorizon(HUGE_MAP, HUGE_MAP, -1);
                                constexpr MilliFunds LARGE_FULL_STREAM = UNIFIED_NEUTRAL_PROPERTY_INCOME * H_LARGE;
                                constexpr MilliFunds LARGE_DELAY1_STREAM = UNIFIED_NEUTRAL_PROPERTY_INCOME * (H_LARGE - 1);
                                constexpr int FAR_ETA_TURNS = 15;
                                constexpr MilliFunds LARGE_FAR_STREAM = UNIFIED_NEUTRAL_PROPERTY_INCOME * (H_LARGE - FAR_ETA_TURNS);
                                expect(resolveMapHorizon(SMALL_MAP, SMALL_MAP, -1) == DEFAULT_ECONOMIC_RELEVANCE_HORIZON &&
                                           H_LARGE > DEFAULT_ECONOMIC_RELEVANCE_HORIZON &&
                                           H_HUGE > H_LARGE &&
                                           resolveMapHorizon(GIANT_MAP, GIANT_MAP, -1) == MAX_MAP_REACH_HORIZON &&
                                           resolveMapHorizon(HUGE_MAP, HUGE_MAP, SHORT_LIMIT) == SHORT_LIMIT &&
                                           scalePaybackToRelevanceHorizon(LARGE_FULL_STREAM, H_LARGE) ==
                                               UNIFIED_NEUTRAL_PROPERTY_INCOME * DEFAULT_ECONOMIC_RELEVANCE_HORIZON &&
                                           scalePaybackToRelevanceHorizon(LARGE_FULL_STREAM, H_LARGE) >
                                               scalePaybackToRelevanceHorizon(LARGE_DELAY1_STREAM, H_LARGE) &&
                                           scalePaybackToRelevanceHorizon(LARGE_FAR_STREAM, H_LARGE) > 0,
                                       "v4.19 H_map + P=10 test: scales reach across huge maps, respects turn limits, anchors city payback to 10 turns, and keeps strict per-turn urgency");

                                // Retired stale pre-v5.14 tank flood and sea counter mocks.

        }
    }
}
