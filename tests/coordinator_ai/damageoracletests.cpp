#include <algorithm>
#include <array>
#include <set>

#include <QPoint>
#include <QRectF>
#include <QStringList>
#include <QVariantMap>

#include "ai/coordinator/damageoracle.h"
#include "ai/coordinator/engineactionbuilder.h"
#include "ai/coreai.h"
#include "coreengine/globalutils.h"
#include "coreengine/memorymanagement.h"
#include "game/gamemap.h"
#include "game/gamerules.h"
#include "game/player.h"
#include "game/terrain.h"
#include "game/unit.h"
#include "game/scopedcombatunitstate.h"
#include "resource_management/weaponmanager.h"
#include "tests/arena/arenatestsupport.h"

namespace
{
constexpr bool MAP_ONLY_LOAD = true;
constexpr bool MAP_FAST_LOAD = false;
constexpr bool MAP_IS_SAVEGAME = false;
constexpr qint32 ATTACKER_PLAYER = 0;
constexpr qint32 DEFENDER_PLAYER = 1;
constexpr qint32 SPAWN_RANGE_EXACT = 0;
constexpr bool SPAWN_IGNORE_MOVEMENT = true;
constexpr float NO_TAKEN_DAMAGE = 0.0f;
constexpr bool IGNORE_OUT_OF_VISION_RANGE = false;
constexpr bool ACCURATE_DAMAGE = false;
constexpr double NO_WEAPON_DAMAGE = -1.0;
const QString MAP_PATH = QStringLiteral("maps/2_player/Plug Mountain.map");
const QString LIGHT_TANK = QStringLiteral("LIGHT_TANK");
const QString ARTILLERY = QStringLiteral("ARTILLERY");

void expect(bool condition, const QString & message, QStringList & failures)
{
    if (!condition)
    {
        failures.append(message);
    }
}

bool findFreeRow(GameMap & map, qint32 length, qint32 & outX, qint32 & outY)
{
    for (qint32 y = map.getMapHeight() - 1; y >= 0; --y)
    {
        for (qint32 x = map.getMapWidth() - length; x >= 0; --x)
        {
            bool free = true;
            for (qint32 offset = 0; offset < length; ++offset)
            {
                free = free && map.getTerrain(x + offset, y)->getUnit() == nullptr;
            }
            if (free)
            {
                outX = x;
                outY = y;
                return true;
            }
        }
    }
    return false;
}

void checkRounding(QStringList & failures)
{
    expect(Coordinator::ceilHpSteps(7.0) == 7, QStringLiteral("whole hp rounded up"), failures);
    expect(Coordinator::ceilHpSteps(7.01) == 8, QStringLiteral("fractional hp not rounded up"), failures);
    expect(Coordinator::damageStepsFrom(7.5, 6.0) == 1, QStringLiteral("partial loss rounding"), failures);
    expect(Coordinator::damageStepsFrom(7.5, 75.0) == 8, QStringLiteral("lethal loss rounding"), failures);
    expect(Coordinator::damageStepsFrom(7.5, -1.0) == 0, QStringLiteral("impossible shot caused loss"), failures);
}

void checkWeaponSelection(Coordinator::DamageOracle & oracle, Unit & tank, Unit & artillery, Unit & defender,
                          QStringList & failures)
{
    WeaponManager* pWeapons = WeaponManager::getInstance();
    const double gun = pWeapons->getBaseDamage(tank.getWeapon1ID(), &defender);
    const double machineGun = pWeapons->getBaseDamage(tank.getWeapon2ID(), &defender);
    expect(oracle.baseDamageAgainst(tank, defender, 1, 1, 1) == std::max(gun, machineGun),
           QStringLiteral("best direct weapon not selected"), failures);
    tank.setAmmo1(0);
    expect(oracle.baseDamageAgainst(tank, defender, 1, 1, 1) == machineGun,
           QStringLiteral("empty primary weapon selected"), failures);
    const double indirect = pWeapons->getBaseDamage(artillery.getWeapon1ID(), &defender);
    expect(oracle.baseDamageAgainst(artillery, defender, 1, 2, 3) == NO_WEAPON_DAMAGE,
           QStringLiteral("indirect weapon fired adjacent"), failures);
    expect(oracle.baseDamageAgainst(artillery, defender, 2, 2, 3) == indirect,
           QStringLiteral("indirect weapon rejected in range"), failures);
    artillery.setAmmo1(0);
    expect(oracle.baseDamageAgainst(artillery, defender, 2, 2, 3) == NO_WEAPON_DAMAGE,
           QStringLiteral("empty indirect weapon selected"), failures);
}

void checkLuckPeekExactness(QStringList & failures)
{
    constexpr int PEEK_TRIAL_COUNT = 50;
    constexpr qint32 PEEK_MAP_SIZE = 8;
    constexpr qint32 PEEK_PLAYER_COUNT = 2;
    constexpr qint32 ATK_X = 2;
    constexpr qint32 ATK_Y = 2;
    constexpr quint32 PEEK_BASE_NONCE = 0x5A3C9E17u;
    constexpr quint32 PEEK_NONCE_STRIDE = 0x9E3779B9u;
    constexpr double MIN_TEST_HP = 5.5;
    constexpr double HP_STEP_INC = 0.5;
    constexpr int HP_MODULUS = 10;

    spGameMap pPeekMap = MemoryManagement::create<GameMap>(PEEK_MAP_SIZE, PEEK_MAP_SIZE, PEEK_PLAYER_COUNT);
    Player* pAtkPlayer = pPeekMap->getPlayer(ATTACKER_PLAYER);
    Player* pDefPlayer = pPeekMap->getPlayer(DEFENDER_PLAYER);
    expect(pAtkPlayer != nullptr && pDefPlayer != nullptr && pPeekMap->getGameRules() != nullptr,
           QStringLiteral("luck peek map fixture invalid"), failures);
    if (pAtkPlayer == nullptr || pDefPlayer == nullptr || pPeekMap->getGameRules() == nullptr)
    {
        return;
    }
    pAtkPlayer->setTeam(ATTACKER_PLAYER);
    pDefPlayer->setTeam(DEFENDER_PLAYER);
    pPeekMap->setCurrentPlayer(ATTACKER_PLAYER);
    pPeekMap->getGameRules()->setFogMode(GameEnums::Fog_Off);
    Unit* pAtk = pPeekMap->spawnUnit(ATK_X, ATK_Y, LIGHT_TANK, pAtkPlayer, SPAWN_RANGE_EXACT, SPAWN_IGNORE_MOVEMENT);
    Unit* pDef = pPeekMap->spawnUnit(ATK_X + 1, ATK_Y, LIGHT_TANK, pDefPlayer, SPAWN_RANGE_EXACT, SPAWN_IGNORE_MOVEMENT);
    expect(pAtk != nullptr && pDef != nullptr, QStringLiteral("luck peek unit spawn failed"), failures);
    if (pAtk == nullptr || pDef == nullptr)
    {
        return;
    }

    const auto savedRng = GlobalUtils::captureRngState();
    GlobalUtils::setUseSeed(true);
    Coordinator::DamageOracle peekOracle(*pPeekMap);
    const std::array<int, 2> defAmmo{pDef->getAmmo1(), pDef->getAmmo2()};

    std::set<qint32> distinctAtkRolls;
    for (int trial = 0; trial < PEEK_TRIAL_COUNT; ++trial)
    {
        const quint32 nonce = PEEK_BASE_NONCE + static_cast<quint32>(trial) * PEEK_NONCE_STRIDE;
        const double atkHp = MIN_TEST_HP + static_cast<double>(trial % HP_MODULUS) * HP_STEP_INC;
        const double defHp = MIN_TEST_HP + static_cast<double>((trial / HP_MODULUS) % HP_MODULUS) * HP_STEP_INC;
        pAtk->setHp(atkHp, false);
        pDef->setHp(defHp, false);

        peekOracle.clear();
        peekOracle.setLuckPeek(nonce, pAtkPlayer->getPlayerID());
        const auto est = peekOracle.estimate(0, *pAtk, {ATK_X, ATK_Y}, 1, *pDef, {ATK_X + 1, ATK_Y});
        const auto atHp = peekOracle.estimateAtHp(0, *pAtk, {ATK_X, ATK_Y}, 1, *pDef, {ATK_X + 1, ATK_Y}, atkHp, defHp, defAmmo);

        Coordinator::PlannedAction planned;
        planned.unitId = pAtk->getUniqueID();
        planned.kind = Coordinator::PlanBundleKind::Fire;
        planned.actionId = QStringLiteral("ACTION_FIRE");
        planned.path = {Coordinator::TilePoint{ATK_X, ATK_Y}};
        planned.destination = Coordinator::TilePoint{ATK_X, ATK_Y};
        planned.target = Coordinator::TilePoint{ATK_X + 1, ATK_Y};
        planned.targetUnitId = pDef->getUniqueID();
        const auto built = Coordinator::buildEngineAction(*pPeekMap, *pAtkPlayer, planned, nonce);

        expect(est.possible && static_cast<bool>(built),
               QStringLiteral("luck peek shot build failed trial=%1 possible=%2 failure=%3")
                   .arg(trial).arg(est.possible).arg(static_cast<int>(built.failure)),
               failures);
        if (!est.possible || !built)
        {
            break;
        }
        built.action->startReading();
        const qint32 tx = built.action->readDataInt32();
        const qint32 ty = built.action->readDataInt32();
        const qint32 atkDmg = built.action->readDataInt32();
        const qint32 atkWep = built.action->readDataInt32();
        const qint32 defDmg = built.action->readDataInt32();
        (void)atkWep;
        const qint32 oracleAtkInt = static_cast<qint32>(est.report.damage);
        const qint32 oracleDefInt = static_cast<qint32>(est.report.counter);
        const qint32 atHpAtkInt = static_cast<qint32>(atHp.damage);
        const qint32 atHpDefInt = static_cast<qint32>(atHp.counter);
        expect(tx == ATK_X + 1 && ty == ATK_Y && atkDmg == oracleAtkInt && atkDmg == atHpAtkInt &&
                   defDmg == oracleDefInt && defDmg == atHpDefInt,
               QStringLiteral("luck peek mismatch trial=%1 engine=(%2,%3) oracle=(%4,%5) atHp=(%6,%7)")
                   .arg(trial).arg(atkDmg).arg(defDmg).arg(oracleAtkInt).arg(oracleDefInt).arg(atHpAtkInt).arg(atHpDefInt),
               failures);
        distinctAtkRolls.insert(atkDmg);
    }
    expect(distinctAtkRolls.size() > 1, QStringLiteral("luck peek trials produced zero variance"), failures);

    GlobalUtils::restoreRngState(savedRng);
}

QVariantMap damageOracle(QObject*, const QVariantMap &)
{
    QStringList failures;
    checkRounding(failures);
    spGameMap pMap = MemoryManagement::create<GameMap>(
        MAP_PATH, MAP_ONLY_LOAD, MAP_FAST_LOAD, MAP_IS_SAVEGAME);
    Player* pAttackerPlayer = pMap->getPlayer(ATTACKER_PLAYER);
    Player* pDefenderPlayer = pMap->getPlayer(DEFENDER_PLAYER);
    qint32 x = -1;
    qint32 y = -1;
    expect(pMap->getGameRules() != nullptr && pAttackerPlayer != nullptr &&
               pDefenderPlayer != nullptr && pAttackerPlayer->isEnemy(pDefenderPlayer),
           QStringLiteral("invalid fixture"), failures);
    expect(findFreeRow(*pMap, 3, x, y), QStringLiteral("no free spawn row"), failures);
    if (!failures.isEmpty())
    {
        return {{QStringLiteral("ok"), false}, {QStringLiteral("failures"), failures}};
    }
    Unit* pAttacker = pMap->spawnUnit(
        x, y, LIGHT_TANK, pAttackerPlayer, SPAWN_RANGE_EXACT, SPAWN_IGNORE_MOVEMENT);
    Unit* pDefender = pMap->spawnUnit(
        x + 1, y, LIGHT_TANK, pDefenderPlayer, SPAWN_RANGE_EXACT, SPAWN_IGNORE_MOVEMENT);
    Unit* pArtillery = pMap->spawnUnit(
        x + 2, y, ARTILLERY, pAttackerPlayer, SPAWN_RANGE_EXACT, SPAWN_IGNORE_MOVEMENT);
    expect(pAttacker != nullptr && pDefender != nullptr && pArtillery != nullptr,
           QStringLiteral("unit spawn failed"), failures);
    if (!failures.isEmpty())
    {
        return {{QStringLiteral("ok"), false}, {QStringLiteral("failures"), failures}};
    }
    Coordinator::DamageOracle oracle(*pMap);
    const QPoint attackerTile(x, y);
    const QPoint defenderTile(x + 1, y);
    const QRectF report = CoreAI::calcVirtuelUnitDamage(
        pMap.get(), pAttacker, NO_TAKEN_DAMAGE, attackerTile, GameEnums::LuckDamageMode_Average,
        pDefender, NO_TAKEN_DAMAGE, defenderTile, GameEnums::LuckDamageMode_Average,
        IGNORE_OUT_OF_VISION_RANGE, ACCURATE_DAMAGE);
    const Coordinator::DamageEstimate estimate = oracle.estimate(
        0, *pAttacker, {x, y}, 1, *pDefender, {x + 1, y});
    expect(estimate.possible && report.x() >= 0, QStringLiteral("legal attack rejected"), failures);
    expect(estimate.damageSteps == Coordinator::damageStepsFrom(pDefender->getHp(), report.x()),
           QStringLiteral("average attack loss mismatch"), failures);
    expect(estimate.counterSteps == Coordinator::damageStepsFrom(pAttacker->getHp(), report.width()),
           QStringLiteral("average counter loss mismatch"), failures);
    const Coordinator::DamageEstimate repeated = oracle.estimate(
        0, *pAttacker, {x, y}, 1, *pDefender, {x + 1, y});
    expect(repeated.damageSteps == estimate.damageSteps && repeated.counterSteps == estimate.counterSteps &&
               oracle.callCount() == 2 && oracle.hitCount() == 1,
           QStringLiteral("memo changed estimate"), failures);
    const double attackerHp = pAttacker->getHp(), defenderHp = pDefender->getHp();
    const std::array<int,2> ammo{pDefender->getAmmo1(), pDefender->getAmmo2()};
    const auto predicted = oracle.estimateAtHp(0, *pAttacker, {x,y}, 1, *pDefender, {x+1,y}, 5.7, 7.6, ammo);
    pAttacker->setHp(5.7, false);
    pDefender->setHp(7.6, false);
    const auto measured = CoreAI::calcVirtuelUnitDamage(pMap.get(), pAttacker, 0, attackerTile,
        GameEnums::LuckDamageMode_Average, pDefender, 0, defenderTile, GameEnums::LuckDamageMode_Average,
        IGNORE_OUT_OF_VISION_RANGE, ACCURATE_DAMAGE);
    pAttacker->setHp(attackerHp, false);
    pDefender->setHp(defenderHp, false);
    expect(predicted.damage == measured.x() && predicted.counter == measured.width(),
           QStringLiteral("an injury on the HP grid is quoted once by the real weapon and terrain scripts"), failures);
    {
        ScopedCombatUnitState outer(*pDefender, 7.6, ammo);
        {
            ScopedCombatUnitState inner(*pDefender, 6.9, {0,0});
            pDefender->setVirtualHpValue(3.5);
            expect(pDefender->getHpRounded() == 7 && pDefender->getVirtualHp() == 3.5 &&
                   pDefender->getUnitValue() == static_cast<int>(pDefender->getCosts() * 6.9 / Unit::MAX_UNIT_HP) &&
                   !pDefender->hasAmmo1() && pAttacker->getHp() == attackerHp,
                   QStringLiteral("nested shot context is confined to the queried defender"), failures);
        }
        expect(pDefender->getHpRounded() == 8 && pDefender->getVirtualHp() == 7.6 && pDefender->getAmmo1() == ammo[0],
               QStringLiteral("leaving a nested quote restores the original projected HP and ammo"), failures);
    }
    expect(pDefender->getHp() == defenderHp && pAttacker->getHp() == attackerHp,
           QStringLiteral("the native board survived all projected battles"), failures);
    oracle.clear();
    expect(oracle.callCount() == 0 && oracle.hitCount() == 0,
           QStringLiteral("clear kept memo counters"), failures);
    checkLuckPeekExactness(failures);
    checkWeaponSelection(oracle, *pAttacker, *pArtillery, *pDefender, failures);
    return {{QStringLiteral("ok"), failures.isEmpty()}, {QStringLiteral("failures"), failures}};
}

[[maybe_unused]] const bool REGISTERED = AiArenaTestSupport::registerOperation(
    QStringLiteral("damageOracle"), damageOracle);
}
