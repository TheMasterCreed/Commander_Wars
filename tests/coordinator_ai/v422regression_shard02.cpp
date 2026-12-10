#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O0,no-var-tracking,no-var-tracking-assignments")
#endif
#include "tests/coordinator_ai/v422regression_common.h"

namespace V422RegressionTests
{
    void runShard02(ExpectFn expect)
    {
        constexpr int MAP_W = 16;
        constexpr int MAP_H = 12;
        constexpr int HORIZON = 10;
        constexpr int SITE_COUNT_THREE = 3;
        constexpr MilliFunds INF_COST = 1'000'000;
        constexpr MilliFunds TANK_COST = 7'000'000;
        constexpr MilliFunds FLAK_COST = 8'000'000;
        constexpr MilliFunds HELI_COST = 9'000'000;
        constexpr MilliFunds MD_COST = 16'000'000;
        constexpr int INF_MOVE = 3;
        constexpr int TANK_MOVE = 6;
        constexpr int MAX_AMMO = 9;
        constexpr double FULL_HP = 10.0;
        constexpr double INF_VS_INF = 55.0;
        constexpr double INF_VS_TANK = 5.0;
        constexpr double INF_VS_HELI = 7.0;
        constexpr double TANK_VS_INF = 75.0;
        constexpr double TANK_VS_TANK = 55.0;
        constexpr double TANK_VS_MD = 15.0;
        constexpr double FLAK_VS_INF = 105.0;
        constexpr double FLAK_VS_TANK = 25.0;
        constexpr double FLAK_VS_HELI = 120.0;
        constexpr double TANK_VS_FLAK = 65.0;
        constexpr double HELI_VS_TANK = 55.0;
        constexpr double HELI_VS_FLAK = 25.0;
        constexpr double HELI_VS_INF = 75.0;
        constexpr double MD_VS_TANK = 85.0;
        constexpr double MD_VS_INF = 105.0;

        MobilityCostGrid grid(MAP_W, MAP_H);
        for (int y = 0; y < MAP_H; ++y)
            for (int x = 0; x < MAP_W; ++x)
                grid.setTileCost(x, y, 1);

        // 14c_stealth_sub_counters_battleship: generic ACTION_STEALTH approach immunity ignores non-detecting ambush while anti-stealth escort still counters.
        {
            constexpr int SEA_W = 14;
            constexpr int SEA_H = 3;
            constexpr int ROW_Y = 1;
            constexpr int SUB_MOVE = 5;
            constexpr int BB_MOVE = 5;
            constexpr int BB_MIN_R = 2;
            constexpr int BB_MAX_R = 6;
            constexpr int CR_MOVE = 6;
            constexpr MilliFunds SUB_COST = 20'000'000;
            constexpr MilliFunds BB_COST = 28'000'000;
            constexpr MilliFunds CR_COST = 18'000'000;
            constexpr MilliFunds BUDGET_20K = 20'000'000;
            constexpr MilliFunds INC_10K = 10'000'000;
            constexpr double SUB_VS_BB = 65.0;
            constexpr double SUB_VS_CR = 25.0;
            constexpr double BB_VS_SUB = 95.0;
            constexpr double CR_VS_SUB = 90.0;
            constexpr TilePoint PORT_TILE{1, ROW_Y};
            constexpr TilePoint BB_TILE{11, ROW_Y};
            constexpr TilePoint CR_TILE{10, ROW_Y};

            MobilityCostGrid seaG(SEA_W, SEA_H);
            for (int y = 0; y < SEA_H; ++y)
                for (int x = 0; x < SEA_W; ++x)
                    seaG.setTileCost(x, y, 1);

            const auto evalSubScenario = [&](bool subCanStealth, bool withCruiserEscort) -> ProductionPlan {
                ProductionModelInput inp;
                inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                inp.width = SEA_W;
                inp.height = SEA_H;
                inp.horizonTurns = HORIZON;
                inp.currentFunds = BUDGET_20K;
                inp.nextTurnIncome = INC_10K;
                inp.grids = {seaG};

                ProductionUnitTemplate sub;
                sub.unitId = QStringLiteral("STEALTH_SUB");
                sub.cost = SUB_COST;
                sub.movementPoints = SUB_MOVE;
                sub.minRange = 1;
                sub.maxRange = 1;
                sub.canMoveAndFire = true;
                sub.hasWeapons = true;
                sub.isStealthCapable = subCanStealth;
                sub.unitType = GameEnums::UnitType_Naval;
                sub.gridId = 0;

                ProductionEnemyUnit bb;
                bb.knowledgeUnitIndex = 0;
                bb.tile = BB_TILE;
                bb.gridId = 0;
                bb.replacementCost = BB_COST;
                bb.hp = FULL_HP;
                bb.movementPoints = BB_MOVE;
                bb.minRange = BB_MIN_R;
                bb.maxRange = BB_MAX_R;
                bb.canMoveAndFire = false;
                bb.canCounterOnRangeAttacks = true;
                bb.unitType = GameEnums::UnitType_Naval;
                bb.perTurnThreat = SUB_COST / 2;

                if (withCruiserEscort)
                {
                    ProductionEnemyUnit cr;
                    cr.knowledgeUnitIndex = 1;
                    cr.tile = CR_TILE;
                    cr.gridId = 0;
                    cr.replacementCost = CR_COST;
                    cr.hp = FULL_HP;
                    cr.movementPoints = CR_MOVE;
                    cr.minRange = 1;
                    cr.maxRange = 1;
                    cr.canMoveAndFire = true;
                    cr.unitType = GameEnums::UnitType_Naval;
                    cr.perTurnThreat = SUB_COST / 2;

                    sub.baseDamageVsEnemy = {SUB_VS_BB, SUB_VS_CR};
                    sub.returnDamageFromEnemy = {0.0, CR_VS_SUB};
                    sub.enemyFirstStrikeVsMe = {BB_VS_SUB, CR_VS_SUB};
                    sub.counterDamageWhenStruck = {0.0, SUB_VS_CR};
                    if (subCanStealth)
                        sub.enemyCanAttackStealthedMe = {0, 1};
                    inp.enemies = {bb, cr};
                    inp.totalEnemyCombatCapital = BB_COST + CR_COST;
                }
                else
                {
                    sub.baseDamageVsEnemy = {SUB_VS_BB};
                    sub.returnDamageFromEnemy = {0.0};
                    sub.enemyFirstStrikeVsMe = {BB_VS_SUB};
                    sub.counterDamageWhenStruck = {0.0};
                    if (subCanStealth)
                        sub.enemyCanAttackStealthedMe = {0};
                    inp.enemies = {bb};
                    inp.totalEnemyCombatCapital = BB_COST;
                }
                inp.templates = {sub};
                inp.sites = {
                    UnifiedProductionSite{.tile = PORT_TILE, .owner = OwnerSign::Ours,
                                          .buildingId = QStringLiteral("HARBOUR"),
                                          .buildableTemplateIndices = {0}},
                };
                UnifiedProductionModel model(inp);
                const std::array<TilePoint, 1> openPort{PORT_TILE};
                return model.planBuilds(openPort, BUDGET_20K);
            };

            const ProductionPlan stealthSolo = evalSubScenario(true, false);
            const ProductionPlan unstealthedSolo = evalSubScenario(false, false);
            const ProductionPlan stealthEscorted = evalSubScenario(true, true);
            const MilliFunds stealthSoloUtil =
                stealthSolo.orders.empty() ? 0 : stealthSolo.orders.front().combatGain;
            const MilliFunds unstealthedSoloUtil =
                unstealthedSolo.orders.empty() ? 0 : unstealthedSolo.orders.front().combatGain;
            const MilliFunds stealthEscortedUtil =
                stealthEscorted.orders.empty() ? 0 : stealthEscorted.orders.front().combatGain;
            expect(!stealthSolo.orders.empty() &&
                       stealthSolo.orders.front().unitId == QStringLiteral("STEALTH_SUB") &&
                       stealthSoloUtil > unstealthedSoloUtil &&
                       stealthEscortedUtil < stealthSoloUtil,
                   "Phase D 14c_stealth_sub_counters_battleship: stealthed Sub ignores Battleship approach ambush while Cruiser escort applies full counter-risk");
        }

        // 14c_stop_trickle_overrun_mass_winnable: 3v0 overrun Front A builds 0 while 1v1 winnable Front B masses combat/cappers.
        {
            constexpr int MAP_W = 18;
            constexpr int MAP_H = 3;
            constexpr int WALL_X = 8;
            constexpr int ROW_Y = 1;
            constexpr int TANK_MOVE = 6;
            constexpr MilliFunds TANK_COST = 7'000'000;
            constexpr MilliFunds CITY_INC = 1'000'000;
            constexpr MilliFunds BUDGET_14K = 14'000'000;
            constexpr MilliFunds INC_10K = 10'000'000;
            constexpr double TANK_VS_TANK = 55.0;
            constexpr TilePoint FAC_A{1, ROW_Y};
            constexpr TilePoint FAC_B{11, ROW_Y};
            constexpr TilePoint EA0{4, ROW_Y};
            constexpr TilePoint EA1{5, ROW_Y};
            constexpr TilePoint EA2{6, ROW_Y};
            constexpr TilePoint FB_LIVE{13, ROW_Y};
            constexpr TilePoint EB0{15, ROW_Y};
            constexpr TilePoint CITY_B1{12, ROW_Y};
            constexpr TilePoint CITY_B2{14, ROW_Y};

            MobilityCostGrid splitG(MAP_W, MAP_H);
            for (int y = 0; y < MAP_H; ++y)
            {
                for (int x = 0; x < MAP_W; ++x)
                {
                    if (x != WALL_X)
                        splitG.setTileCost(x, y, 1);
                }
            }

            ProductionModelInput inp;
            inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
            inp.width = MAP_W;
            inp.height = MAP_H;
            inp.horizonTurns = HORIZON;
            inp.currentFunds = BUDGET_14K;
            inp.nextTurnIncome = INC_10K;
            inp.grids = {splitG};

            ProductionUnitTemplate tank;
            tank.unitId = QStringLiteral("TANK_UNIT");
            tank.cost = TANK_COST;
            tank.movementPoints = TANK_MOVE;
            tank.minRange = 1;
            tank.maxRange = 1;
            tank.canMoveAndFire = true;
            tank.hasWeapons = true;
            tank.gridId = 0;
            tank.baseDamageVsEnemy = {TANK_VS_TANK, TANK_VS_TANK, TANK_VS_TANK, TANK_VS_TANK};
            tank.returnDamageFromEnemy = {TANK_VS_TANK, TANK_VS_TANK, TANK_VS_TANK, TANK_VS_TANK};
            tank.enemyFirstStrikeVsMe = {TANK_VS_TANK, TANK_VS_TANK, TANK_VS_TANK, TANK_VS_TANK};
            tank.counterDamageWhenStruck = {TANK_VS_TANK, TANK_VS_TANK, TANK_VS_TANK, TANK_VS_TANK};
            inp.templates = {tank};

            const auto makeEnemyTank = [&](int ki, TilePoint t) {
                ProductionEnemyUnit e;
                e.knowledgeUnitIndex = ki;
                e.tile = t;
                e.gridId = 0;
                e.replacementCost = TANK_COST;
                e.hp = FULL_HP;
                e.movementPoints = TANK_MOVE;
                e.minRange = 1;
                e.maxRange = 1;
                e.canMoveAndFire = true;
                return e;
            };
            constexpr int IDX_E2 = 2;
            constexpr int IDX_E3 = 3;
            inp.enemies = {makeEnemyTank(0, EA0), makeEnemyTank(1, EA1), makeEnemyTank(IDX_E2, EA2), makeEnemyTank(IDX_E3, EB0)};
            inp.friendlyCombatUnits = {
                ProductionFriendlyCombatUnit{.tile = FB_LIVE, .gridId = 0, .movementPoints = TANK_MOVE,
                                             .minRange = 1, .maxRange = 1, .canMoveAndFire = true,
                                             .canCapture = false, .liveCapital = TANK_COST},
            };
            inp.totalFriendlyCombatCapital = TANK_COST;
            inp.friendlyDirectCapital = TANK_COST;
            inp.friendlyDirectVehicleCount = 1;
            inp.friendlyCombatUnitCount = 1;
            inp.totalEnemyCombatCapital = TANK_COST * (IDX_E3 + 1);
            inp.properties = {
                ProductionCapturableProperty{.tile = CITY_B1, .income = CITY_INC, .owner = OwnerSign::Neutral, .claimedTurn = HORIZON},
                ProductionCapturableProperty{.tile = CITY_B2, .income = CITY_INC, .owner = OwnerSign::Neutral, .claimedTurn = HORIZON},
            };
            inp.sites = {
                UnifiedProductionSite{.tile = FAC_A, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"),
                                      .buildableTemplateIndices = {0}, .ownerIncome = CITY_INC},
                UnifiedProductionSite{.tile = FAC_B, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"),
                                      .buildableTemplateIndices = {0}, .ownerIncome = CITY_INC},
            };

            UnifiedProductionModel model(inp);
            const std::array<TilePoint, 2> openSites{FAC_A, FAC_B};
            const ProductionPlan plan = model.planBuilds(openSites, BUDGET_14K);
            bool builtOnA = false;
            bool builtOnB = false;
            for (const auto & ord : plan.orders)
            {
                if (ord.tile == FAC_A) builtOnA = true;
                if (ord.tile == FAC_B) builtOnB = true;
            }
            expect(!builtOnA && builtOnB,
                   "Phase D 14c_stop_trickle_overrun_mass_winnable: builds 0 on 3v0 overrun Front A and builds on winnable Front B");
        }

        // 14c_imminent_pad_overrun_wave1_and_hold: doomed isolated pad gets 0 Wave-1 value and avoids doomed Tank sacrifice, while HQ-adjacent holds.
        {
            constexpr int MAP_W = 16;
            constexpr int MAP_H = 3;
            constexpr int WALL_X = 8;
            constexpr int ROW_Y = 1;
            constexpr int TANK_MOVE = 6;
            constexpr int INF_MOVE = 3;
            constexpr MilliFunds HEAVY_COST = 16'000'000;
            constexpr MilliFunds TANK_COST = 7'000'000;
            constexpr MilliFunds INF_COST = 1'000'000;
            constexpr MilliFunds HQ_LOSS = 30'000'000;
            constexpr MilliFunds CITY_INC = 1'000'000;
            constexpr MilliFunds BUDGET_7K = 7'000'000;
            constexpr MilliFunds INC_7K = 7'000'000;
            constexpr double HEAVY_VS_TANK = 105.0;
            constexpr double HEAVY_VS_INF = 75.0;
            constexpr double TANK_VS_HEAVY = 15.0;
            constexpr double TANK_VS_INF = 75.0;
            constexpr double INF_VS_HEAVY = 1.0;
            constexpr double INF_VS_INF = 55.0;
            constexpr double INF_VS_TANK = 5.0;
            constexpr TilePoint HQ_TILE{0, ROW_Y};
            constexpr TilePoint FAC_A{1, ROW_Y};
            constexpr TilePoint FAC_B{11, ROW_Y};
            constexpr TilePoint E_HEAVY_A{2, ROW_Y};
            constexpr TilePoint E_INF_A{3, ROW_Y};
            constexpr TilePoint CITY_B{13, ROW_Y};

            MobilityCostGrid splitG(MAP_W, MAP_H);
            for (int y = 0; y < MAP_H; ++y)
            {
                for (int x = 0; x < MAP_W; ++x)
                {
                    if (x != WALL_X)
                        splitG.setTileCost(x, y, 1);
                }
            }

            const auto buildOverrunInput = [&](bool hqAdjacent) {
                ProductionModelInput inp;
                inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                inp.width = MAP_W;
                inp.height = MAP_H;
                inp.horizonTurns = HORIZON;
                inp.currentFunds = BUDGET_7K;
                inp.nextTurnIncome = INC_7K;
                inp.grids = {splitG};

                ProductionUnitTemplate tank;
                tank.unitId = QStringLiteral("TANK_UNIT");
                tank.cost = TANK_COST;
                tank.movementPoints = TANK_MOVE;
                tank.minRange = 1;
                tank.maxRange = 1;
                tank.canMoveAndFire = true;
                tank.hasWeapons = true;
                tank.gridId = 0;
                tank.baseDamageVsEnemy = {TANK_VS_HEAVY, TANK_VS_INF};
                tank.returnDamageFromEnemy = {HEAVY_VS_TANK, INF_VS_TANK};
                tank.enemyFirstStrikeVsMe = {HEAVY_VS_TANK, INF_VS_TANK};
                tank.counterDamageWhenStruck = {TANK_VS_HEAVY, TANK_VS_INF};

                ProductionUnitTemplate inf;
                inf.unitId = QStringLiteral("INF_UNIT");
                inf.cost = INF_COST;
                inf.movementPoints = INF_MOVE;
                inf.minRange = 1;
                inf.maxRange = 1;
                inf.canMoveAndFire = true;
                inf.canCapture = true;
                inf.captureRate = UNIT_HP_STEPS;
                inf.hasWeapons = true;
                inf.gridId = 0;
                inf.baseDamageVsEnemy = {INF_VS_HEAVY, INF_VS_INF};
                inf.returnDamageFromEnemy = {HEAVY_VS_INF, INF_VS_INF};
                inf.enemyFirstStrikeVsMe = {HEAVY_VS_INF, INF_VS_INF};
                inf.counterDamageWhenStruck = {INF_VS_HEAVY, INF_VS_INF};

                inp.templates = {tank, inf};
                ProductionEnemyUnit eHeavy;
                eHeavy.knowledgeUnitIndex = 0;
                eHeavy.tile = E_HEAVY_A;
                eHeavy.gridId = 0;
                eHeavy.replacementCost = HEAVY_COST;
                eHeavy.hp = FULL_HP;
                eHeavy.movementPoints = TANK_MOVE;
                eHeavy.canMoveAndFire = true;

                ProductionEnemyUnit eInf;
                eInf.knowledgeUnitIndex = 1;
                eInf.tile = E_INF_A;
                eInf.gridId = 0;
                eInf.replacementCost = INF_COST;
                eInf.hp = FULL_HP;
                eInf.movementPoints = INF_MOVE;
                eInf.canMoveAndFire = true;
                eInf.canCapture = true;
                eInf.captureRate = UNIT_HP_STEPS;

                inp.enemies = {eHeavy, eInf};
                inp.totalEnemyCombatCapital = HEAVY_COST + INF_COST;
                inp.friendlyCombatUnits = {
                    ProductionFriendlyCombatUnit{.tile = FAC_B, .gridId = 0, .movementPoints = TANK_MOVE,
                                                 .minRange = 1, .maxRange = 1, .canMoveAndFire = true,
                                                 .canCapture = false, .liveCapital = TANK_COST},
                };
                inp.totalFriendlyCombatCapital = TANK_COST;
                inp.properties = {
                    ProductionCapturableProperty{.tile = CITY_B, .income = CITY_INC, .owner = OwnerSign::Neutral, .claimedTurn = HORIZON},
                };
                UnifiedProductionSite siteA;
                siteA.tile = FAC_A;
                siteA.owner = OwnerSign::Ours;
                siteA.buildingId = QStringLiteral("FACTORY");
                siteA.buildableTemplateIndices = {0, 1};
                siteA.ownerIncome = CITY_INC;
                siteA.enemyCanStrikeInE0 = {1, 1};
                siteA.enemyCapperCanStepInE0 = {0, 1};

                UnifiedProductionSite siteB;
                siteB.tile = FAC_B;
                siteB.owner = OwnerSign::Ours;
                siteB.buildingId = QStringLiteral("FACTORY");
                siteB.buildableTemplateIndices = {0, 1};
                siteB.ownerIncome = CITY_INC;
                inp.sites = {siteA, siteB};

                if (hqAdjacent)
                {
                    inp.ownProperties = {
                        ProductionOwnProperty{.tile = HQ_TILE, .captureLoss = HQ_LOSS, .isHq = true},
                    };
                    inp.ownStrategicLoss.emplace(std::pair{FAC_A.x, FAC_A.y}, HQ_LOSS);
                }
                return inp;
            };

            const ProductionModelInput isoInp = buildOverrunInput(false);
            ProductionModelInput onlyAInp = isoInp;
            onlyAInp.sites = {isoInp.sites[0]};
            ProductionModelInput onlyBInp = isoInp;
            onlyBInp.sites = {isoInp.sites[1]};
            const UnifiedProductionModel onlyAModel(onlyAInp);
            const UnifiedProductionModel onlyBModel(onlyBInp);
            const std::array<TilePoint, 0> noOpen{};
            const ProductionPlan wave1APlan = onlyAModel.planBuilds(noOpen, 0);
            const ProductionPlan wave1BPlan = onlyBModel.planBuilds(noOpen, 0);

            const UnifiedProductionModel isoModel(isoInp);
            const std::array<TilePoint, 1> openA{FAC_A};
            const ProductionPlan isoTankPlan = isoModel.planBuilds(openA, TANK_COST);
            bool builtTankOnIsoA = false;
            for (const auto & ord : isoTankPlan.orders)
                if (ord.tile == FAC_A && ord.unitId == QStringLiteral("TANK_UNIT"))
                    builtTankOnIsoA = true;
            const ProductionPlan isoInfPlan = isoModel.planBuilds(openA, INF_COST);

            const ProductionModelInput hqInp = buildOverrunInput(true);
            const UnifiedProductionModel hqModel(hqInp);
            const ProductionPlan hqInfPlan = hqModel.planBuilds(openA, INF_COST);

            expect(wave1APlan.tomorrowUtility == 0 && wave1BPlan.tomorrowUtility > 0 &&
                       !builtTankOnIsoA && hqInfPlan.todayUtility > isoInfPlan.todayUtility &&
                       hqInfPlan.todayUtility > 0,
                   "Phase D 14c_imminent_pad_overrun_wave1_and_hold: doomed isolated pad gets 0 Wave-1 value and avoids Tank sacrifice while HQ-adjacent holds");
        }

        // 14c_evacuate_overrun_island_transport: Lander scores conserved evacuation > 0 when doomTurn > meetTurn, 0 when doomed or winning.
        {
            constexpr int MAP_W = 19;
            constexpr int MAP_H = 3;
            constexpr int ISL_A_END = 10;
            constexpr int ISL_B_START = 15;
            constexpr int ROW_Y = 1;
            constexpr int TANK_MOVE = 6;
            constexpr int LANDER_MOVE = 6;
            constexpr int LANDER_CAP = 2;
            constexpr MilliFunds TANK_COST = 7'000'000;
            constexpr MilliFunds LANDER_COST = 12'000'000;
            constexpr MilliFunds BUDGET_12K = 12'000'000;
            constexpr MilliFunds INC_10K = 10'000'000;
            constexpr double TANK_VS_TANK = 55.0;
            constexpr TilePoint PORT_TILE{11, ROW_Y};
            constexpr TilePoint SAFE_FAC_B{16, ROW_Y};
            constexpr TilePoint F_TANK_0{9, ROW_Y};
            constexpr TilePoint F_TANK_1{10, ROW_Y};
            constexpr TilePoint E_FAR_0{0, 0};
            constexpr TilePoint E_FAR_1{0, ROW_Y};
            constexpr TilePoint E_FAR_2{0, 2};
            constexpr TilePoint E_FAR_3{1, 0};
            constexpr TilePoint E_FAR_4{1, 2};
            constexpr TilePoint E_NEAR_0{7, 0};
            constexpr TilePoint E_NEAR_1{7, ROW_Y};
            constexpr TilePoint E_NEAR_2{7, 2};
            constexpr TilePoint E_NEAR_3{8, 0};
            constexpr TilePoint E_NEAR_4{8, 2};

            MobilityCostGrid landG(MAP_W, MAP_H);
            MobilityCostGrid seaG(MAP_W, MAP_H);
            std::vector<std::uint8_t> shoreMask(static_cast<std::size_t>(MAP_W * MAP_H), 0);
            for (int y = 0; y < MAP_H; ++y)
            {
                for (int x = 0; x < MAP_W; ++x)
                {
                    if (x <= ISL_A_END || x >= ISL_B_START)
                        landG.setTileCost(x, y, 1);
                    if (x >= ISL_A_END && x <= ISL_B_START)
                        seaG.setTileCost(x, y, 1);
                }
            }
            shoreMask[static_cast<std::size_t>(ROW_Y * MAP_W + ISL_A_END)] = 1;
            shoreMask[static_cast<std::size_t>(ROW_Y * MAP_W + ISL_B_START)] = 1;

            enum class EvacCase { DelayedOverrun, ImminentDoom, Winning };
            const auto evalEvacGain = [&](EvacCase mode) -> MilliFunds {
                ProductionModelInput inp;
                inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                inp.width = MAP_W;
                inp.height = MAP_H;
                inp.horizonTurns = HORIZON;
                inp.currentFunds = BUDGET_12K;
                inp.nextTurnIncome = INC_10K;
                inp.grids = {landG, seaG};

                const std::vector<TilePoint> enemyTiles = mode == EvacCase::DelayedOverrun
                    ? std::vector<TilePoint>{E_FAR_0, E_FAR_1, E_FAR_2, E_FAR_3, E_FAR_4}
                    : (mode == EvacCase::ImminentDoom
                           ? std::vector<TilePoint>{E_NEAR_0, E_NEAR_1, E_NEAR_2, E_NEAR_3, E_NEAR_4}
                           : std::vector<TilePoint>{E_FAR_1});

                ProductionUnitTemplate tank;
                tank.unitId = QStringLiteral("TANK_UNIT");
                tank.cost = TANK_COST;
                tank.movementPoints = TANK_MOVE;
                tank.minRange = 1;
                tank.maxRange = 1;
                tank.canMoveAndFire = true;
                tank.hasWeapons = true;
                tank.gridId = 0;
                tank.baseDamageVsEnemy.assign(enemyTiles.size(), TANK_VS_TANK);
                tank.returnDamageFromEnemy.assign(enemyTiles.size(), TANK_VS_TANK);
                tank.enemyFirstStrikeVsMe.assign(enemyTiles.size(), TANK_VS_TANK);
                tank.counterDamageWhenStruck.assign(enemyTiles.size(), TANK_VS_TANK);

                ProductionUnitTemplate lander;
                lander.unitId = QStringLiteral("LANDER_UNIT");
                lander.cost = LANDER_COST;
                lander.movementPoints = LANDER_MOVE;
                lander.loadingPlace = LANDER_CAP;
                lander.isTransporter = true;
                lander.unitType = GameEnums::UnitType_Naval;
                lander.gridId = 1;
                lander.transportableTemplateIndices = {0};
                lander.canLoadAtCell = shoreMask;
                lander.canUnloadAtCell = shoreMask;

                inp.templates = {tank, lander};
                for (std::size_t i = 0; i < enemyTiles.size(); ++i)
                {
                    ProductionEnemyUnit e;
                    e.knowledgeUnitIndex = static_cast<int>(i);
                    e.tile = enemyTiles[i];
                    e.gridId = 0;
                    e.replacementCost = TANK_COST;
                    e.hp = FULL_HP;
                    e.movementPoints = TANK_MOVE;
                    e.canMoveAndFire = true;
                    inp.enemies.push_back(e);
                }
                inp.totalEnemyCombatCapital = static_cast<MilliFunds>(enemyTiles.size()) * TANK_COST;
                inp.friendlyPassengers = {
                    ProductionFriendlyPassenger{.tile = F_TANK_0, .gridId = 0, .movementPoints = TANK_MOVE,
                                                .canCapture = false, .captureRate = 0, .hasWeapons = true,
                                                .liveCapital = TANK_COST, .templateIndex = 0},
                    ProductionFriendlyPassenger{.tile = F_TANK_1, .gridId = 0, .movementPoints = TANK_MOVE,
                                                .canCapture = false, .captureRate = 0, .hasWeapons = true,
                                                .liveCapital = TANK_COST, .templateIndex = 0},
                };
                inp.friendlyCombatUnits = {
                    ProductionFriendlyCombatUnit{.tile = F_TANK_0, .gridId = 0, .movementPoints = TANK_MOVE,
                                                 .minRange = 1, .maxRange = 1, .canMoveAndFire = true,
                                                 .canCapture = false, .liveCapital = TANK_COST},
                    ProductionFriendlyCombatUnit{.tile = F_TANK_1, .gridId = 0, .movementPoints = TANK_MOVE,
                                                 .minRange = 1, .maxRange = 1, .canMoveAndFire = true,
                                                 .canCapture = false, .liveCapital = TANK_COST},
                };
                inp.totalFriendlyCombatCapital = TANK_COST * 2;
                inp.friendlyDirectCapital = TANK_COST * 2;
                inp.friendlyDirectVehicleCount = 2;
                inp.friendlyCombatUnitCount = 2;
                inp.sites = {
                    UnifiedProductionSite{.tile = PORT_TILE, .owner = OwnerSign::Ours,
                                          .buildingId = QStringLiteral("HARBOUR"), .buildableTemplateIndices = {1}},
                    UnifiedProductionSite{.tile = SAFE_FAC_B, .owner = OwnerSign::Ours,
                                          .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}},
                };
                UnifiedProductionModel model(inp);
                const std::array<TilePoint, 1> openPort{PORT_TILE};
                const ProductionPlan plan = model.planBuilds(openPort, BUDGET_12K);
                return plan.orders.empty() ? 0 : plan.orders.front().transportGain;
            };

            const MilliFunds evacOverrun = evalEvacGain(EvacCase::DelayedOverrun);
            const MilliFunds evacDoomed = evalEvacGain(EvacCase::ImminentDoom);
            const MilliFunds evacWinning = evalEvacGain(EvacCase::Winning);
            expect(evacOverrun > 0 && evacDoomed == 0 && evacWinning == 0,
                   "Phase D 14c_evacuate_overrun_island_transport: conserved evacuation transportGain > 0 when doomTurn > meetTurn and 0 when doomed or winning");
        }

        // 14c_symmetric_ally_enemy_parity: exact geometric mirror yields identical overrun status and production valuation.
        {
            constexpr int MAP_W = 12;
            constexpr int MAP_H = 3;
            constexpr int ROW_Y = 1;
            constexpr int TANK_MOVE = 6;
            constexpr MilliFunds TANK_COST = 7'000'000;
            constexpr MilliFunds BUDGET_7K = 7'000'000;
            constexpr MilliFunds INC_7K = 7'000'000;
            constexpr double TANK_VS_TANK = 55.0;

            MobilityCostGrid openG(MAP_W, MAP_H);
            for (int y = 0; y < MAP_H; ++y)
                for (int x = 0; x < MAP_W; ++x)
                    openG.setTileCost(x, y, 1);

            const auto evalMirrored = [&](bool mirrorX) -> std::pair<bool, MilliFunds> {
                const auto mx = [&](int x) { return mirrorX ? (MAP_W - 1 - x) : x; };
                ProductionModelInput inp;
                inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                inp.width = MAP_W;
                inp.height = MAP_H;
                inp.horizonTurns = HORIZON;
                inp.currentFunds = BUDGET_7K;
                inp.nextTurnIncome = INC_7K;
                inp.grids = {openG};

                ProductionUnitTemplate tank;
                tank.unitId = QStringLiteral("TANK_UNIT");
                tank.cost = TANK_COST;
                tank.movementPoints = TANK_MOVE;
                tank.minRange = 1;
                tank.maxRange = 1;
                tank.canMoveAndFire = true;
                tank.hasWeapons = true;
                tank.gridId = 0;
                tank.baseDamageVsEnemy = {TANK_VS_TANK, TANK_VS_TANK};
                tank.returnDamageFromEnemy = {TANK_VS_TANK, TANK_VS_TANK};
                tank.enemyFirstStrikeVsMe = {TANK_VS_TANK, TANK_VS_TANK};
                tank.counterDamageWhenStruck = {TANK_VS_TANK, TANK_VS_TANK};
                inp.templates = {tank};

                constexpr int EX0 = 3;
                constexpr int EX1 = 4;
                ProductionEnemyUnit e0;
                e0.knowledgeUnitIndex = 0;
                e0.tile = {mx(EX0), ROW_Y};
                e0.gridId = 0;
                e0.replacementCost = TANK_COST;
                e0.hp = FULL_HP;
                e0.movementPoints = TANK_MOVE;
                e0.canMoveAndFire = true;

                ProductionEnemyUnit e1 = e0;
                e1.knowledgeUnitIndex = 1;
                e1.tile = {mx(EX1), ROW_Y};

                inp.enemies = {e0, e1};
                inp.totalEnemyCombatCapital = TANK_COST * 2;
                inp.sites = {
                    UnifiedProductionSite{.tile = {mx(1), ROW_Y}, .owner = OwnerSign::Ours,
                                          .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}},
                };
                UnifiedProductionModel model(inp);
                const std::array<TilePoint, 1> openS{TilePoint{mx(1), ROW_Y}};
                const ProductionPlan plan = model.planBuilds(openS, BUDGET_7K);
                return {plan.tomorrowUtility == 0, plan.totalValue};
            };

            const auto [ovA, valA] = evalMirrored(false);
            const auto [ovB, valB] = evalMirrored(true);
            expect(ovA == ovB && ovA && valA == valB,
                   "Phase D 14c_symmetric_ally_enemy_parity: mirrored overrun board yields identical overrun flag and production value");
        }

        // 14h_prod_hybrid_antitank_and_battleship: hybrid Anti-Tank melee counter and Battleship ranged counter-fire trade parity.
        {
            constexpr MilliFunds AT_COST = 11'000'000;
            constexpr MilliFunds TANK_COST = 7'000'000;
            constexpr MilliFunds BB_COST = 28'000'000;
            constexpr MilliFunds RKT_COST = 15'000'000;
            constexpr int AT_MAX_R = 3;
            constexpr int BB_MIN_R = 3;
            constexpr int BB_MAX_R = 5;
            constexpr int FIRE_DIST_THREE = 3;
            constexpr double TANK_VS_AT = 45.0;
            constexpr double AT_VS_TANK = 75.0;
            constexpr double RKT_VS_BB = 55.0;
            constexpr double BB_VS_RKT = 85.0;

            // (a) Anti-Tank (minRange=1, maxRange=3, canMoveAndFire=false) counters melee attack at distance 1.
            ProductionUnitTemplate atTmpl;
            atTmpl.cost = AT_COST;
            atTmpl.minRange = 1;
            atTmpl.maxRange = AT_MAX_R;
            atTmpl.canMoveAndFire = false;
            atTmpl.hasWeapons = true;

            ProductionUnitTemplate pureArtTmpl = atTmpl;
            pureArtTmpl.minRange = 2;

            ProductionEnemyUnit enemyTank;
            enemyTank.replacementCost = TANK_COST;
            enemyTank.hp = FULL_HP;
            enemyTank.minRange = 1;
            enemyTank.maxRange = 1;
            enemyTank.canMoveAndFire = true;

            const double threatVsAt = UnifiedProductionModel::enemyFirstStrikeNetThreat(
                atTmpl, enemyTank, TANK_VS_AT, AT_VS_TANK, 1);
            const double threatVsPureArt = UnifiedProductionModel::enemyFirstStrikeNetThreat(
                pureArtTmpl, enemyTank, TANK_VS_AT, AT_VS_TANK, 1);

            // (b) Battleship (minRange=3, maxRange=5, canCounterOnRangeAttacks=true) counters ranged fire at distance 3..5.
            ProductionUnitTemplate bbTmpl;
            bbTmpl.cost = BB_COST;
            bbTmpl.minRange = BB_MIN_R;
            bbTmpl.maxRange = BB_MAX_R;
            bbTmpl.canMoveAndFire = true;
            bbTmpl.canCounterOnRangeAttacks = true;
            bbTmpl.hasWeapons = true;

            ProductionUnitTemplate bbNoRangeCtr = bbTmpl;
            bbNoRangeCtr.canCounterOnRangeAttacks = false;

            ProductionEnemyUnit enemyRocket;
            enemyRocket.replacementCost = RKT_COST;
            enemyRocket.hp = FULL_HP;
            enemyRocket.minRange = BB_MIN_R;
            enemyRocket.maxRange = BB_MAX_R;
            enemyRocket.canMoveAndFire = false;

            const double threatVsHybridBb = UnifiedProductionModel::enemyFirstStrikeNetThreat(
                bbTmpl, enemyRocket, RKT_VS_BB, BB_VS_RKT, FIRE_DIST_THREE);
            const double threatVsNoCtrBb = UnifiedProductionModel::enemyFirstStrikeNetThreat(
                bbNoRangeCtr, enemyRocket, RKT_VS_BB, BB_VS_RKT, FIRE_DIST_THREE);

            expect(threatVsAt < threatVsPureArt && threatVsHybridBb < threatVsNoCtrBb,
                   "Phase D 14h_prod_hybrid_antitank_and_battleship: Anti-Tank distance-1 counter and Battleship ranged counter reduce enemy first-strike net threat");
        }

        // 14c_wave0_transport_capper_pairing: Day-1 island start pairs Wave-0 T_HELI + Wave-0 INFANTRY in BOTH site orders.
        {
            constexpr int MAP_W = 12;
            constexpr int MAP_H = 3;
            constexpr int HOME_END = 3;
            constexpr int REMOTE_START = 7;
            constexpr int ROW_Y = 1;
            constexpr int INF_MOVE = 3;
            constexpr int HELI_MOVE = 6;
            constexpr MilliFunds INF_COST = 1'000'000;
            constexpr MilliFunds HELI_COST = 5'000'000;
            constexpr MilliFunds CITY_INC = 1'000'000;
            constexpr MilliFunds BUDGET_6K = 6'000'000;
            constexpr MilliFunds INC_6K = 6'000'000;
            constexpr TilePoint AIRP_TILE{1, ROW_Y};
            constexpr TilePoint FAC_TILE{2, ROW_Y};
            constexpr TilePoint CITY_R1{7, ROW_Y};
            constexpr TilePoint CITY_R2{8, ROW_Y};
            constexpr TilePoint CITY_R3{9, ROW_Y};

            MobilityCostGrid footG(MAP_W, MAP_H);
            MobilityCostGrid airG(MAP_W, MAP_H);
            for (int y = 0; y < MAP_H; ++y)
            {
                for (int x = 0; x < MAP_W; ++x)
                {
                    airG.setTileCost(x, y, 1);
                    if (x <= HOME_END || x >= REMOTE_START)
                        footG.setTileCost(x, y, 1);
                }
            }

            const auto evalDay1Order = [&](bool factoryFirst) -> ProductionPlan {
                ProductionModelInput inp;
                inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                inp.width = MAP_W;
                inp.height = MAP_H;
                inp.horizonTurns = HORIZON;
                inp.currentFunds = BUDGET_6K;
                inp.nextTurnIncome = INC_6K;
                inp.grids = {footG, airG};

                ProductionUnitTemplate inf;
                inf.unitId = QStringLiteral("INF_UNIT");
                inf.cost = INF_COST;
                inf.movementPoints = INF_MOVE;
                inf.canCapture = true;
                inf.captureRate = UNIT_HP_STEPS;
                inf.gridId = 0;

                ProductionUnitTemplate heli;
                heli.unitId = QStringLiteral("THELI_UNIT");
                heli.cost = HELI_COST;
                heli.movementPoints = HELI_MOVE;
                heli.loadingPlace = 1;
                heli.isTransporter = true;
                heli.bypassesGroundDefense = true;
                heli.gridId = 1;
                heli.transportableTemplateIndices = {0};

                inp.templates = {inf, heli};
                inp.properties = {
                    ProductionCapturableProperty{.tile = CITY_R1, .income = CITY_INC, .owner = OwnerSign::Neutral, .claimedTurn = HORIZON},
                    ProductionCapturableProperty{.tile = CITY_R2, .income = CITY_INC, .owner = OwnerSign::Neutral, .claimedTurn = HORIZON},
                    ProductionCapturableProperty{.tile = CITY_R3, .income = CITY_INC, .owner = OwnerSign::Neutral, .claimedTurn = HORIZON},
                };
                const UnifiedProductionSite airSite{.tile = AIRP_TILE, .owner = OwnerSign::Ours,
                                                    .buildingId = QStringLiteral("AIRPORT"), .buildableTemplateIndices = {1}};
                const UnifiedProductionSite facSite{.tile = FAC_TILE, .owner = OwnerSign::Ours,
                                                    .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}};
                inp.sites = factoryFirst ? std::vector<UnifiedProductionSite>{facSite, airSite}
                                         : std::vector<UnifiedProductionSite>{airSite, facSite};
                UnifiedProductionModel model(inp);
                const std::array<TilePoint, 2> openSites = factoryFirst
                    ? std::array<TilePoint, 2>{FAC_TILE, AIRP_TILE}
                    : std::array<TilePoint, 2>{AIRP_TILE, FAC_TILE};
                return model.planBuilds(openSites, BUDGET_6K);
            };

            const ProductionPlan planAirFirst = evalDay1Order(false);
            const ProductionPlan planFacFirst = evalDay1Order(true);
            const auto hasBoth = [](const ProductionPlan & p) {
                bool gotHeli = false;
                bool gotInf = false;
                for (const auto & o : p.orders)
                {
                    if (o.unitId == QStringLiteral("THELI_UNIT")) gotHeli = true;
                    if (o.unitId == QStringLiteral("INF_UNIT")) gotInf = true;
                }
                return gotHeli && gotInf;
            };
            expect(hasBoth(planAirFirst) && hasBoth(planFacFirst) && planAirFirst.totalValue == planFacFirst.totalValue,
                   "Phase D 14c_wave0_transport_capper_pairing: Wave-0 pairs T_HELI + INFANTRY symmetrically in both site orders");
        }

        // v56_b: Production counter curHp truncation limits Heavy/Recon multi-target inflation and lethal sea intercept zeros transportGain.
        {
            constexpr int CB_W = 14;
            constexpr int CB_H = 4;
            constexpr MilliFunds RECON_COST = 4'000'000;
            constexpr MilliFunds ARTY_COST = 6'000'000;
            constexpr MilliFunds BUDGET_16K = 16'000'000;
            constexpr int RECON_MOVE = 8;
            constexpr int ARTY_MOVE = 5;
            constexpr int ARTY_MIN_R = 2;
            constexpr int ARTY_MAX_R = 3;
            constexpr int MD_MOVE = 5;
            constexpr double RECON_VS_INF = 70.0;
            constexpr double INF_VS_RECON = 12.0;
            constexpr double ARTY_VS_MD = 45.0;
            constexpr double ARTY_VS_RECON = 80.0;
            constexpr double TANK_VS_RECON = 85.0;
            constexpr double RECON_VS_TANK = 6.0;
            constexpr TilePoint FAC_OWN{1, 1};
            constexpr TilePoint E_INF_0{6, 1};
            constexpr TilePoint E_INF_1{7, 1};
            constexpr TilePoint E_INF_2{8, 1};
            constexpr TilePoint E_INF_3{9, 1};
            constexpr TilePoint E_ARTY_0{7, 2};
            constexpr TilePoint E_ARTY_1{8, 2};
            constexpr TilePoint E_TANK_0{7, 0};

            MobilityCostGrid flatG(CB_W, CB_H);
            for (int y = 0; y < CB_H; ++y)
                for (int x = 0; x < CB_W; ++x)
                    flatG.setTileCost(x, y, 1);

            const auto evalCombatWithCounters = [&](bool buildHeavy, bool includeCounters) -> MilliFunds {
                ProductionModelInput inp;
                inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                inp.width = CB_W;
                inp.height = CB_H;
                inp.horizonTurns = HORIZON;
                inp.currentFunds = BUDGET_16K;
                inp.nextTurnIncome = BUDGET_16K;
                inp.grids = {flatG};

                const std::vector<TilePoint> infPos{E_INF_0, E_INF_1, E_INF_2, E_INF_3};
                for (std::size_t i = 0; i < infPos.size(); ++i)
                {
                    ProductionEnemyUnit e;
                    e.knowledgeUnitIndex = static_cast<int>(i);
                    e.tile = infPos[i];
                    e.gridId = 0;
                    e.replacementCost = INF_COST;
                    e.hp = FULL_HP;
                    e.movementPoints = INF_MOVE;
                    e.canMoveAndFire = true;
                    e.canCapture = true;
                    inp.enemies.push_back(e);
                }
                if (includeCounters)
                {
                    if (buildHeavy)
                    {
                        for (const TilePoint at : {E_ARTY_0, E_ARTY_1})
                        {
                            ProductionEnemyUnit ea;
                            ea.knowledgeUnitIndex = static_cast<int>(inp.enemies.size());
                            ea.tile = at;
                            ea.gridId = 0;
                            ea.replacementCost = ARTY_COST;
                            ea.hp = FULL_HP;
                            ea.movementPoints = ARTY_MOVE;
                            ea.minRange = ARTY_MIN_R;
                            ea.maxRange = ARTY_MAX_R;
                            ea.canMoveAndFire = false;
                            inp.enemies.push_back(ea);
                        }
                    }
                    else
                    {
                        ProductionEnemyUnit et;
                        et.knowledgeUnitIndex = static_cast<int>(inp.enemies.size());
                        et.tile = E_TANK_0;
                        et.gridId = 0;
                        et.replacementCost = TANK_COST;
                        et.hp = FULL_HP;
                        et.movementPoints = TANK_MOVE;
                        et.canMoveAndFire = true;
                        inp.enemies.push_back(et);
                    }
                }
                ProductionUnitTemplate tmpl;
                tmpl.unitId = buildHeavy ? QStringLiteral("HEAVY_TANK") : QStringLiteral("RECON");
                tmpl.cost = buildHeavy ? MD_COST : RECON_COST;
                tmpl.movementPoints = buildHeavy ? MD_MOVE : RECON_MOVE;
                tmpl.minRange = 1;
                tmpl.maxRange = 1;
                tmpl.canMoveAndFire = true;
                tmpl.hasWeapons = true;
                tmpl.gridId = 0;
                const std::size_t ec = inp.enemies.size();
                tmpl.baseDamageVsEnemy.assign(ec, buildHeavy ? MD_VS_INF : RECON_VS_INF);
                tmpl.returnDamageFromEnemy.assign(ec, buildHeavy ? 0.0 : INF_VS_RECON);
                tmpl.enemyFirstStrikeVsMe.assign(ec, buildHeavy ? 0.0 : INF_VS_RECON);
                tmpl.counterDamageWhenStruck.assign(ec, buildHeavy ? MD_VS_INF : RECON_VS_INF);
                if (includeCounters)
                {
                    for (std::size_t ei = infPos.size(); ei < ec; ++ei)
                    {
                        if (buildHeavy)
                        {
                            tmpl.baseDamageVsEnemy[ei] = 0.0;
                            tmpl.returnDamageFromEnemy[ei] = 0.0;
                            tmpl.enemyFirstStrikeVsMe[ei] = ARTY_VS_MD;
                            tmpl.counterDamageWhenStruck[ei] = 0.0;
                        }
                        else
                        {
                            tmpl.baseDamageVsEnemy[ei] = RECON_VS_TANK;
                            tmpl.returnDamageFromEnemy[ei] = TANK_VS_RECON;
                            tmpl.enemyFirstStrikeVsMe[ei] = TANK_VS_RECON;
                            tmpl.counterDamageWhenStruck[ei] = RECON_VS_TANK;
                        }
                    }
                }
                inp.templates = {tmpl};
                inp.sites = {UnifiedProductionSite{
                    .tile = FAC_OWN, .owner = OwnerSign::Ours,
                    .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}}};
                UnifiedProductionModel model(inp);
                const std::array<TilePoint, 1> openFac{FAC_OWN};
                const ProductionPlan plan = model.planBuilds(openFac, BUDGET_16K);
                return plan.orders.empty() ? 0 : plan.orders.front().combatGain;
            };

            const MilliFunds heavyNoCtr = evalCombatWithCounters(true, false);
            const MilliFunds heavyWithArty = evalCombatWithCounters(true, true);
            const MilliFunds reconNoCtr = evalCombatWithCounters(false, false);
            const MilliFunds reconWithTank = evalCombatWithCounters(false, true);
            expect(heavyNoCtr > 0 && heavyWithArty < heavyNoCtr &&
                       reconNoCtr > 0 && reconWithTank < reconNoCtr,
                   "v56_b: live counter curHp truncation curbs Heavy Tank and Recon multi-target combatGain inflation");

            constexpr int SEA_W = 10;
            constexpr int SEA_H = 3;
            constexpr int ROW_Y = 1;
            constexpr int LANDER_MOVE = 6;
            constexpr int BSHIP_MOVE = 5;
            constexpr int BSHIP_MIN_R = 2;
            constexpr int BSHIP_MAX_R = 6;
            constexpr MilliFunds LANDER_COST = 12'000'000;
            constexpr MilliFunds BSHIP_COST = 28'000'000;
            constexpr MilliFunds TOWN_INC = 1'000'000;
            constexpr double BSHIP_VS_LANDER = 110.0;
            constexpr TilePoint HARBOR_A{1, ROW_Y};
            constexpr TilePoint PASS_A{0, ROW_Y};
            constexpr TilePoint BEACH_B{7, ROW_Y};
            constexpr TilePoint CITY_B{8, ROW_Y};
            constexpr TilePoint BSHIP_POS{4, ROW_Y};

            MobilityCostGrid lGrid(SEA_W, SEA_H);
            MobilityCostGrid sGrid(SEA_W, SEA_H);
            std::vector<std::uint8_t> shore(static_cast<std::size_t>(SEA_W * SEA_H), 0);
            for (int y = 0; y < SEA_H; ++y)
            {
                for (int x = 0; x < SEA_W; ++x)
                {
                    if (x <= 1 || x >= BEACH_B.x)
                        lGrid.setTileCost(x, y, 1);
                    if (x >= 1 && x <= BEACH_B.x)
                        sGrid.setTileCost(x, y, 1);
                }
            }
            shore[static_cast<std::size_t>(ROW_Y * SEA_W + 1)] = 1;
            shore[static_cast<std::size_t>(ROW_Y * SEA_W + BEACH_B.x)] = 1;

            const auto evalSeaLander = [&](bool withBattleship) -> MilliFunds {
                ProductionModelInput inp;
                inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                inp.width = SEA_W;
                inp.height = SEA_H;
                inp.horizonTurns = HORIZON;
                inp.currentFunds = LANDER_COST;
                inp.nextTurnIncome = LANDER_COST;
                inp.grids = {lGrid, sGrid};

                ProductionUnitTemplate infT;
                infT.unitId = QStringLiteral("INFANTRY");
                infT.cost = INF_COST;
                infT.movementPoints = INF_MOVE;
                infT.canCapture = true;
                infT.captureRate = UNIT_HP_STEPS;
                infT.gridId = 0;

                ProductionUnitTemplate landerT;
                landerT.unitId = QStringLiteral("LANDER");
                landerT.cost = LANDER_COST;
                landerT.movementPoints = LANDER_MOVE;
                landerT.loadingPlace = 2;
                landerT.isTransporter = true;
                landerT.unitType = GameEnums::UnitType_Naval;
                landerT.gridId = 1;
                landerT.transportableTemplateIndices = {0};
                landerT.canLoadAtCell = shore;
                landerT.canUnloadAtCell = shore;

                if (withBattleship)
                {
                    ProductionEnemyUnit bs;
                    bs.knowledgeUnitIndex = 0;
                    bs.tile = BSHIP_POS;
                    bs.gridId = 1;
                    bs.replacementCost = BSHIP_COST;
                    bs.hp = FULL_HP;
                    bs.movementPoints = BSHIP_MOVE;
                    bs.minRange = BSHIP_MIN_R;
                    bs.maxRange = BSHIP_MAX_R;
                    bs.canMoveAndFire = false;
                    bs.unitType = GameEnums::UnitType_Naval;
                    inp.enemies.push_back(bs);
                    landerT.enemyFirstStrikeVsMe = {BSHIP_VS_LANDER};
                    landerT.baseDamageVsEnemy = {0.0};
                    landerT.returnDamageFromEnemy = {BSHIP_VS_LANDER};
                    landerT.counterDamageWhenStruck = {0.0};
                }
                inp.templates = {infT, landerT};
                inp.friendlyPassengers = {ProductionFriendlyPassenger{
                    .tile = PASS_A, .gridId = 0, .movementPoints = INF_MOVE,
                    .canCapture = true, .captureRate = UNIT_HP_STEPS, .hasWeapons = true,
                    .liveCapital = INF_COST, .templateIndex = 0}};
                inp.properties = {ProductionCapturableProperty{
                    .tile = CITY_B, .income = TOWN_INC, .owner = OwnerSign::Neutral,
                    .claimedTurn = HORIZON}};
                inp.sites = {UnifiedProductionSite{
                    .tile = HARBOR_A, .owner = OwnerSign::Ours,
                    .buildingId = QStringLiteral("HARBOUR"), .buildableTemplateIndices = {1}}};
                UnifiedProductionModel model(inp);
                const std::array<TilePoint, 1> openPort{HARBOR_A};
                const ProductionPlan plan = model.planBuilds(openPort, LANDER_COST);
                return plan.orders.empty() ? 0 : plan.orders.front().transportGain;
            };

            const MilliFunds trSafe = evalSeaLander(false);
            const MilliFunds trLethal = evalSeaLander(true);
            expect(trSafe > 0 && trLethal == 0,
                   "v56_b: evaluateTransportGain zeros transportGain when sea-lane maxInterceptLoss is lethal");
        }

        // v56_c: resolveConfiguredHorizon handles Auto, clamps [4, 20], and respects active turn limits.
        {
            constexpr std::int32_t STD_SPAN = 18;
            constexpr std::int32_t LARGE_SPAN = 40;
            constexpr std::int32_t EXPLICIT_H6 = 6;
            constexpr std::int32_t EXPLICIT_H16 = 16;
            constexpr std::int32_t TURN_LIMIT_5 = 5;
            constexpr std::int32_t TOO_HIGH_H = 30;
            expect(resolveConfiguredHorizon(STD_SPAN, STD_SPAN, -1, COORDINATED_HORIZON_AUTO) == DEFAULT_ECONOMIC_RELEVANCE_HORIZON &&
                       resolveConfiguredHorizon(LARGE_SPAN, LARGE_SPAN, -1, COORDINATED_HORIZON_AUTO) > DEFAULT_ECONOMIC_RELEVANCE_HORIZON &&
                       resolveConfiguredHorizon(LARGE_SPAN, LARGE_SPAN, -1, EXPLICIT_H6) == EXPLICIT_H6 &&
                       resolveConfiguredHorizon(STD_SPAN, STD_SPAN, -1, 1) == MIN_CONFIGURED_HORIZON &&
                       resolveConfiguredHorizon(STD_SPAN, STD_SPAN, -1, TOO_HIGH_H) == MAX_CONFIGURED_HORIZON &&
                       resolveConfiguredHorizon(STD_SPAN, STD_SPAN, TURN_LIMIT_5, EXPLICIT_H16) == TURN_LIMIT_5,
                   "v56_c: resolveConfiguredHorizon honors Auto scaling, [4, 20] clamp, explicit override, and active turn limit");
        }
    }
}
