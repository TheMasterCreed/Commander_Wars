#include "coreengine/jsvanillafastpaths.h"

#include <algorithm>
#include <array>
#include <utility>

#include "coreengine/globalutils.h"
#include "coreengine/interpreter.h"
#include "coreengine/jsthis.h"
#include "game/building.h"
#include "game/co.h"
#include "game/gameaction.h"
#include "game/gamemap.h"
#include "game/gamerules.h"
#include "game/mapentityindex.h"
#include "game/player.h"
#include "game/terrain.h"
#include "game/unit.h"
#include "resource_management/weaponmanager.h"

namespace
{
    constexpr std::size_t WEAPON_SNAPSHOT_CAPACITY = 128;
    constexpr std::size_t MOVEMENT_SNAPSHOT_CAPACITY = 32;
    constexpr std::size_t CONST_INT_SNAPSHOT_CAPACITY = 64;
    constexpr std::size_t MOD_TOUCHED_CAPACITY = 128;
    constexpr std::size_t INITIAL_TABLE_CAPACITY = 16;
    constexpr std::size_t LOAD_NUMERATOR = 65;
    constexpr std::size_t LOAD_DENOMINATOR = 100;

    constexpr qint32 BUILDING_DEFAULT_DEFENSE = 3;
    constexpr quint32 BUILDING_DEFAULT_INCOME = 1000;
    constexpr qint32 RANKING_MAX_RANG = 3;
    constexpr qint32 RANKING_CO_BONUS = 20;

    constexpr double HP_SCALE_DIVISOR = 10.0;
    constexpr double BASE_PERCENT = 100.0;
    constexpr double AW_CLASSIC_DEFENSE_BASE = 200.0;
    constexpr double FAST_INACCURATE_LUCK = 5.0;
    constexpr qint32 ACTION_FIRE_DEFAULT_LUCK = 10;

    constexpr qint32 DEF_ZERO = 0;
    constexpr qint32 DEF_ONE = 1;
    constexpr qint32 DEF_TWO = 2;
    constexpr qint32 DEF_THREE = 3;
    constexpr qint32 DEF_FOUR = 4;

    constexpr qint32 INC_ZERO = 0;
    constexpr qint32 INC_TWO_THOUSAND = 2000;
    constexpr qint32 INC_THREE_THOUSAND = 3000;

    constexpr std::size_t HOVERCRAFT_CIRCLE_OFFSET_COUNT = 12;
    constexpr std::array<std::pair<qint32, qint32>, HOVERCRAFT_CIRCLE_OFFSET_COUNT> HOVERCRAFT_CIRCLE_OFFSETS = {{
        {-2, 0}, {-1, -1}, {-1, 0}, {-1, 1},
        {0, -2}, {0, -1}, {0, 1}, {0, 2},
        {1, -1}, {1, 0}, {1, 1}, {2, 0}
    }};

    constexpr std::array<const char*, JsVanillaFastPaths::ACTION_FIRE_SLOT_COUNT> ACTION_FIRE_METHOD_NAMES = {
        "calcBattleDamage",
        "calcBattleDamage2",
        "calcBattleDamage3",
        "calcBattleDamage4",
        "calcAttackerWeaponDamage",
        "calcAttackerDamage",
        "calcDefenderWeaponDamage",
        "calcDefenderDamage",
        "calcDamage",
        "getDefaultLuck",
        "predictSupportDamageReduction",
        "calcEnviromentDamage"
    };

    struct BaseTerrainDefSpec
    {
        const char* objectId;
        qint32 wasteDefense;
        qint32 normalDefense;
    };

    constexpr std::array<BaseTerrainDefSpec, JsVanillaFastPaths::BASE_TERRAIN_DEFENSE_COUNT> BASE_TERRAIN_SPECS = {{
        {"__BASEDESTROYED_WELD", DEF_ZERO, DEF_ONE},
        {"__BASEFOREST", DEF_TWO, DEF_THREE},
        {"__BASEMOUNTAIN", DEF_THREE, DEF_FOUR},
        {"__BASERUIN", DEF_ZERO, DEF_ONE},
        {"__BASEWASTELAND", DEF_ONE, DEF_TWO}
    }};

    struct ConstIntSpec
    {
        const char* objectId;
        qint32 value;
    };

    constexpr std::size_t VANILLA_TERRAIN_CONST_DEF_COUNT = 10;
    constexpr std::array<ConstIntSpec, VANILLA_TERRAIN_CONST_DEF_COUNT> VANILLA_TERRAIN_CONST_DEFS = {{
        {"DESERT", DEF_ONE},
        {"FIRE", DEF_ZERO},
        {"FOG", DEF_ONE},
        {"PLAINS", DEF_ONE},
        {"PLAINS_DESTROYED", DEF_ONE},
        {"PLAINS_PLASMA", DEF_ONE},
        {"REAF", DEF_TWO},
        {"ROUGH_SEA", DEF_TWO},
        {"SNOW", DEF_ONE},
        {"WASTE", DEF_ZERO}
    }};

    constexpr std::size_t VANILLA_BUILDING_CONST_DEF_COUNT = 11;
    constexpr std::array<ConstIntSpec, VANILLA_BUILDING_CONST_DEF_COUNT> VANILLA_BUILDING_CONST_DEFS = {{
        {"__ZBLACKHOLE_FACTORYBASE", DEF_ZERO},
        {"__ZVOLCANBASE", DEF_ZERO},
        {"DEPOT", DEF_TWO},
        {"FIELD_BASE", DEF_THREE},
        {"FORTHQ", DEF_FOUR},
        {"HQ", DEF_FOUR},
        {"POWERPLANT", DEF_TWO},
        {"SILO", DEF_TWO},
        {"SILO_ROCKET", DEF_TWO},
        {"TEMPORARY_AIRPORT", DEF_ONE},
        {"TEMPORARY_HARBOUR", DEF_ONE}
    }};

    constexpr std::size_t VANILLA_BUILDING_CONST_INC_COUNT = 18;
    constexpr std::array<ConstIntSpec, VANILLA_BUILDING_CONST_INC_COUNT> VANILLA_BUILDING_CONST_INCS = {{
        {"__ZBLACKHOLE_FACTORYBASE", INC_ZERO},
        {"__ZVOLCANBASE", INC_ZERO},
        {"DEPOT", INC_ZERO},
        {"FIELD_BASE", INC_ZERO},
        {"MINE", INC_THREE_THOUSAND},
        {"OILRIG", INC_THREE_THOUSAND},
        {"PIPESTATION", INC_TWO_THOUSAND},
        {"POWERPLANT", INC_ZERO},
        {"RADAR", INC_ZERO},
        {"SILO", INC_ZERO},
        {"SILO_ROCKET", INC_ZERO},
        {"TEMPORARY_AIRPORT", INC_ZERO},
        {"TEMPORARY_HARBOUR", INC_ZERO},
        {"TOWER", INC_ZERO},
        {"ZDESTROYED_GATE_E_W", INC_ZERO},
        {"ZDESTROYED_GATE_N_S", INC_ZERO},
        {"ZGATE_E_W", INC_ZERO},
        {"ZGATE_N_S", INC_ZERO}
    }};

    struct VanillaWeaponSpec
    {
        const char* weaponId;
        const char* tableOwnerId;
    };

    constexpr std::size_t VANILLA_WEAPON_COUNT = 51;
    constexpr std::array<VanillaWeaponSpec, VANILLA_WEAPON_COUNT> VANILLA_WEAPONS = {{
        {"WEAPON_A_AIR_GUN", "WEAPON_A_AIR_GUN"},
        {"WEAPON_A_TANK_CANNON", "WEAPON_A_TANK_CANNON"},
        {"WEAPON_AIR_TO_AIR_MISSILE", "WEAPON_AIR_TO_AIR_MISSILE"},
        {"WEAPON_AIR_TO_GROUND_MISSILE", "WEAPON_AIR_TO_GROUND_MISSILE"},
        {"WEAPON_AIRPLANE_MG", "WEAPON_AIRPLANE_MG"},
        {"WEAPON_ANTI_AIR_MISSILE", "WEAPON_ANTI_AIR_MISSILE"},
        {"WEAPON_ANTI_SHIP_CANNON", "WEAPON_ANTI_SHIP_CANNON"},
        {"WEAPON_ANTI_SHIP_CRUISER_MISSILE", "WEAPON_ANTI_SHIP_CRUISER_MISSILE"},
        {"WEAPON_ANTI_SHIP_MISSILE", "WEAPON_ANTI_SHIP_MISSILE"},
        {"WEAPON_BATTLECRUISER_A_AIR_GUN", "WEAPON_BATTLECRUISER_A_AIR_GUN"},
        {"WEAPON_BATTLESHIP_CANNON", "WEAPON_BATTLESHIP_CANNON"},
        {"WEAPON_BAZOOKA", "WEAPON_BAZOOKA"},
        {"WEAPON_BIKE_BAZOOKA", "WEAPON_BIKE_BAZOOKA"},
        {"WEAPON_BOAT_TORPEDO", "WEAPON_BOAT_TORPEDO"},
        {"WEAPON_BOMB", "WEAPON_BOMB"},
        {"WEAPON_CANNON", "WEAPON_CANNON"},
        {"WEAPON_CARGO", "WEAPON_CARGO"},
        {"WEAPON_CARRIER_ANTI_AIR_MISSILE", "WEAPON_CARRIER_ANTI_AIR_MISSILE"},
        {"WEAPON_DESIGNATOR", "WEAPON_CANNON"},
        {"WEAPON_FIREBOMB", "WEAPON_FIREBOMB"},
        {"WEAPON_FLARE", "WEAPON_FLARE"},
        {"WEAPON_FLARE_MG", "WEAPON_FLARE_MG"},
        {"WEAPON_FRIGATE_NAVAL_GUN", "WEAPON_FRIGATE_NAVAL_GUN"},
        {"WEAPON_GATLING", "WEAPON_GATLING"},
        {"WEAPON_GUNBOAT_NAVAL_GUN", "WEAPON_GUNBOAT_NAVAL_GUN"},
        {"WEAPON_HEAVY_HOVERCRAFT_GUN", "WEAPON_HEAVY_HOVERCRAFT_GUN"},
        {"WEAPON_HEAVY_HOVERCRAFT_MG", "WEAPON_HEAVY_HOVERCRAFT_MG"},
        {"WEAPON_HEAVY_TANK_GUN", "WEAPON_HEAVY_TANK_GUN"},
        {"WEAPON_HEAVY_TANK_MG", "WEAPON_HEAVY_TANK_MG"},
        {"WEAPON_HOVERCRAFT_GUN", "WEAPON_HOVERCRAFT_GUN"},
        {"WEAPON_HOVERCRAFT_MG", "WEAPON_HOVERCRAFT_MG"},
        {"WEAPON_HOVERVULCAN_CANNON", "WEAPON_HOVERVULCAN_CANNON"},
        {"WEAPON_INFANTRY_MG", "WEAPON_INFANTRY_MG"},
        {"WEAPON_K_HELI_MG", "WEAPON_K_HELI_MG"},
        {"WEAPON_LIGHT_TANK_GUN", "WEAPON_LIGHT_TANK_GUN"},
        {"WEAPON_LIGHT_TANK_MG", "WEAPON_LIGHT_TANK_MG"},
        {"WEAPON_MECH_MG", "WEAPON_MECH_MG"},
        {"WEAPON_MEGATANK_GUN", "WEAPON_MEGATANK_GUN"},
        {"WEAPON_MEGATANK_MG", "WEAPON_MEGATANK_MG"},
        {"WEAPON_MOTORBIKE_MG", "WEAPON_MOTORBIKE_MG"},
        {"WEAPON_NEOTANK_GUN", "WEAPON_NEOTANK_GUN"},
        {"WEAPON_NEOTANK_MG", "WEAPON_NEOTANK_MG"},
        {"WEAPON_PIPERUNNER_MISSILE", "WEAPON_PIPERUNNER_MISSILE"},
        {"WEAPON_RECON_MG", "WEAPON_RECON_MG"},
        {"WEAPON_ROCKET_MISSILE", "WEAPON_ROCKET_MISSILE"},
        {"WEAPON_SNIPER", "WEAPON_SNIPER"},
        {"WEAPON_STEALTHROCKET", "WEAPON_STEALTHROCKET"},
        {"WEAPON_TANKHUNTER_GUN", "WEAPON_HEAVY_TANK_GUN"},
        {"WEAPON_TORPEDO", "WEAPON_TORPEDO"},
        {"WEAPON_VULCAN_CANNON", "WEAPON_VULCAN_CANNON"},
        {"WEAPON_WATERPLANE_MISSILE", "WEAPON_WATERPLANE_MISSILE"}
    }};

    struct VanillaMovementSpec
    {
        const char* movementId;
        JsVanillaFastPaths::VanillaMovementKind kind;
    };

    constexpr std::size_t VANILLA_MOVEMENT_COUNT = 13;
    constexpr std::array<VanillaMovementSpec, VANILLA_MOVEMENT_COUNT> VANILLA_MOVEMENTS = {{
        {"MOVE_AIR", JsVanillaFastPaths::VanillaMovementKind::Air},
        {"MOVE_BOAT", JsVanillaFastPaths::VanillaMovementKind::ShipAndBoat},
        {"MOVE_CRAWLER", JsVanillaFastPaths::VanillaMovementKind::LandStandard},
        {"MOVE_FEET", JsVanillaFastPaths::VanillaMovementKind::LandStandard},
        {"MOVE_HOELLIUM", JsVanillaFastPaths::VanillaMovementKind::LandStandard},
        {"MOVE_HOVERCRAFT", JsVanillaFastPaths::VanillaMovementKind::Hovercraft},
        {"MOVE_MECH", JsVanillaFastPaths::VanillaMovementKind::LandStandard},
        {"MOVE_PIPERUNNER", JsVanillaFastPaths::VanillaMovementKind::TableOnly},
        {"MOVE_SHIP", JsVanillaFastPaths::VanillaMovementKind::ShipAndBoat},
        {"MOVE_SMALL_BOAT", JsVanillaFastPaths::VanillaMovementKind::SmallBoat},
        {"MOVE_TANK", JsVanillaFastPaths::VanillaMovementKind::LandStandard},
        {"MOVE_TIRE_A", JsVanillaFastPaths::VanillaMovementKind::LandStandard},
        {"MOVE_TIRE_B", JsVanillaFastPaths::VanillaMovementKind::LandStandard}
    }};

    QString extractRelativeScriptKey(const QString& scriptPath)
    {
        QString normalized = scriptPath;
        normalized.replace(QLatin1Char('\\'), QLatin1Char('/'));
        const QString lower = normalized.toLower();
        const QString marker = QStringLiteral("/scripts/");
        const qsizetype idx = lower.lastIndexOf(marker);
        if (idx >= 0)
        {
            return lower.mid(idx + marker.size());
        }
        return QString();
    }

    bool isAllyGateOrFortHq(const QString& id)
    {
        return id == QStringLiteral("ZGATE_E_W") ||
               id == QStringLiteral("ZGATE_N_S") ||
               id == QStringLiteral("FORTHQ");
    }

    qint32 allyGateMoveCost(Terrain* pTerrain, Unit* pUnit)
    {
        Building* pBuilding = pTerrain->getBuilding();
        if (pUnit != nullptr && pUnit->getOwner() != nullptr && pBuilding != nullptr &&
            pUnit->getOwner()->isAlly(pBuilding->getOwner()))
        {
            return 1;
        }
        return -1;
    }

    bool isSeaOrLake(const QString& terrainId)
    {
        return terrainId == QStringLiteral("SEA") ||
               terrainId == QStringLiteral("LAKE");
    }

    bool isHovercraftCrossable(const QString& id)
    {
        return id == QStringLiteral("HARBOUR") ||
               id == QStringLiteral("BEACH") ||
               id == QStringLiteral("TEMPORARY_HARBOUR") ||
               id == QStringLiteral("RIVER") ||
               id == QStringLiteral("TELEPORTTILE");
    }

    template <typename EntryT, typename KeyGetter>
    EntryT* flatTableFindMutable(std::vector<EntryT>& table, const QString& key, KeyGetter&& getKey)
    {
        if (table.empty())
        {
            return nullptr;
        }
        const std::uint64_t hash = JsCallbackRegistry::hashString(key);
        const std::size_t mask = table.size() - 1;
        std::size_t idx = static_cast<std::size_t>(hash) & mask;
        while (table[idx].occupied)
        {
            if (table[idx].hash == hash && getKey(table[idx]) == key)
            {
                return &table[idx];
            }
            idx = (idx + 1) & mask;
        }
        return nullptr;
    }

    template <typename EntryT, typename KeyGetter>
    const EntryT* flatTableFind(const std::vector<EntryT>& table, const QString& key, KeyGetter&& getKey)
    {
        return flatTableFindMutable(const_cast<std::vector<EntryT>&>(table), key, std::forward<KeyGetter>(getKey));
    }

    template <typename EntryT, typename KeyGetter, typename MakeEntry>
    void flatTableInsertFirst(std::vector<EntryT>& table, std::size_t& count,
                              const QString& key, KeyGetter&& getKey, MakeEntry&& makeEntry)
    {
        if (table.empty())
        {
            table.resize(INITIAL_TABLE_CAPACITY);
        }
        if ((count + 1) * LOAD_DENOMINATOR >= table.size() * LOAD_NUMERATOR)
        {
            std::vector<EntryT> next(table.size() * 2);
            const std::size_t nextMask = next.size() - 1;
            for (const auto& entry : table)
            {
                if (!entry.occupied)
                {
                    continue;
                }
                std::size_t idx = static_cast<std::size_t>(entry.hash) & nextMask;
                while (next[idx].occupied)
                {
                    idx = (idx + 1) & nextMask;
                }
                next[idx] = entry;
            }
            table.swap(next);
        }
        const std::uint64_t hash = JsCallbackRegistry::hashString(key);
        const std::size_t mask = table.size() - 1;
        std::size_t idx = static_cast<std::size_t>(hash) & mask;
        while (table[idx].occupied)
        {
            // Keep first-inserted entry (matches JS linear-scan first-match and snapshot-once rules).
            if (table[idx].hash == hash && getKey(table[idx]) == key)
            {
                return;
            }
            idx = (idx + 1) & mask;
        }
        table[idx] = makeEntry(hash);
        ++count;
    }
}

JsVanillaFastPaths::JsVanillaFastPaths()
    : m_vanillaWeapons(WEAPON_SNAPSHOT_CAPACITY),
      m_vanillaMovements(MOVEMENT_SNAPSHOT_CAPACITY),
      m_vanillaConstDefenses(CONST_INT_SNAPSHOT_CAPACITY),
      m_vanillaConstIncomes(CONST_INT_SNAPSHOT_CAPACITY),
      m_modTouched(MOD_TOUCHED_CAPACITY)
{
}

void JsVanillaFastPaths::attachEngine(Interpreter* pInterpreter, JsCallbackRegistry* pRegistry,
                                      const QJSValue& globalObject, std::uint64_t initialEpoch)
{
    clearVanillaSnapshots();
    clearEpochCaches();
    m_pInterpreter = pInterpreter;
    m_pRegistry = pRegistry;
    m_globalObject = globalObject;
    m_cacheEpoch = initialEpoch;
}

void JsVanillaFastPaths::invalidate(std::uint64_t newEpoch)
{
    m_cacheEpoch = newEpoch;
    clearEpochCaches();
}

void JsVanillaFastPaths::clearForShutdown()
{
    clearEpochCaches();
    clearVanillaSnapshots();
    m_globalObject = QJSValue();
    m_pInterpreter = nullptr;
    m_pRegistry = nullptr;
}

void JsVanillaFastPaths::clearEpochCaches()
{
    m_unitTypeToGroundChecked = false;
    m_unitTypeToGroundVanilla = false;
    m_weaponGetDamageFromTableChecked = false;
    m_weaponGetDamageFromTableVanilla = false;
    m_movementGetFromTableChecked = false;
    m_movementGetFromTableVanilla = false;
    m_actionFireChecked = false;
    m_actionFireVanilla = false;
    m_capturableBuildingsCompiled = false;
    m_capturableBuildingsValid = false;
    m_capturableBuildings.clear();
    m_rankingCompiled = false;
    m_rankingOffensiveValid = false;
    m_rankingDefensiveValid = false;
    m_rankingOffensiveBonus.clear();
    m_rankingDefensiveBonus.clear();
    m_damageTables.clear();
    m_movementTables.clear();
    m_movementMetaByHandle.clear();
    m_actionLists.clear();
    m_transportLists.clear();
    m_terrainIsWaste.clear();
    m_terrainDefenseByHandle.clear();
    m_buildingDefenseByHandle.clear();
    m_buildingIncomeByHandle.clear();
}

void JsVanillaFastPaths::clearVanillaSnapshots()
{
    m_unitUseTerrainDefense = QJSValue();
    m_unitUseTerrainHide = QJSValue();
    m_unitGetUnitDamage = QJSValue();
    m_unitGetTypeOfWeapon1 = QJSValue();
    m_unitGetTypeOfWeapon2 = QJSValue();
    m_unitCanUseWeapon = QJSValue();
    m_unitCanAttackStealthedUnit = QJSValue();
    m_unitTypeToGround = QJSValue();
    m_unitGetTransportUnits = QJSValue();
    m_unitGetActions = QJSValue();
    m_buildingGetDefense = QJSValue();
    m_buildingGetBaseIncome = QJSValue();
    m_buildingGetActions = QJSValue();
    m_weaponGetDamageFromTable = QJSValue();
    m_weaponCalculateDamage = QJSValue();
    m_movementTableGetFromTable = QJSValue();
    m_rankingGetMaxRang = QJSValue();
    m_rankingGetOffensiveBonus = QJSValue();
    m_rankingGetDefensiveBonus = QJSValue();
    m_actionCaptureGetCapturableBuildings = QJSValue();
    m_actionMissileGetMissileBuildings = QJSValue();
    for (auto& handle : m_actionFireHandles)
    {
        handle = QJSValue();
    }
    for (auto& spec : m_baseTerrainDefense)
    {
        spec = BaseTerrainDefenseSnapshot{};
    }
    m_vanillaWeapons.assign(WEAPON_SNAPSHOT_CAPACITY, WeaponSnapshotEntry{});
    m_vanillaWeaponCount = 0;
    m_vanillaMovements.assign(MOVEMENT_SNAPSHOT_CAPACITY, MovementSnapshotEntry{});
    m_vanillaMovementCount = 0;
    m_vanillaConstDefenses.assign(CONST_INT_SNAPSHOT_CAPACITY, ConstIntSnapshotEntry{});
    m_vanillaConstDefenseCount = 0;
    m_vanillaConstIncomes.assign(CONST_INT_SNAPSHOT_CAPACITY, ConstIntSnapshotEntry{});
    m_vanillaConstIncomeCount = 0;
    m_modTouched.assign(MOD_TOUCHED_CAPACITY, ModTouchedEntry{});
    m_modTouchedCount = 0;
}

bool JsVanillaFastPaths::isModTouched(const QString& key) const
{
    return m_modTouchedCount > 0 &&
           flatTableFind(m_modTouched, key, [](const ModTouchedEntry& e) -> const QString& { return e.key; }) != nullptr;
}

void JsVanillaFastPaths::markModTouched(const QString& key)
{
    flatTableInsertFirst(
        m_modTouched, m_modTouchedCount, key,
        [](const ModTouchedEntry& e) -> const QString& { return e.key; },
        [&key](std::uint64_t hash) { return ModTouchedEntry{key, hash, true}; });
}

void JsVanillaFastPaths::captureHandleOnce(QJSValue& slot, const QJSValue& obj, const char* methodName)
{
    // Never overwrite a previously captured vanilla handle so later overrides cannot poison identity checks.
    if (slot.isCallable() || !obj.isObject())
    {
        return;
    }
    QJSValue candidate = obj.property(QString::fromLatin1(methodName));
    if (candidate.isCallable())
    {
        slot = candidate;
    }
}

void JsVanillaFastPaths::insertWeaponSnapshot(const QString& weaponId, const QString& tableOwnerId, const QJSValue& func)
{
    if (!func.isCallable())
    {
        return;
    }
    flatTableInsertFirst(
        m_vanillaWeapons, m_vanillaWeaponCount, weaponId,
        [](const WeaponSnapshotEntry& e) -> const QString& { return e.weaponId; },
        [&weaponId, &tableOwnerId, &func](std::uint64_t hash)
        {
            return WeaponSnapshotEntry{weaponId, tableOwnerId, hash, func, 0, JsObjectRef::INVALID_HANDLE, true};
        });
}

JsVanillaFastPaths::WeaponSnapshotEntry* JsVanillaFastPaths::findWeaponSnapshotMutable(const QString& weaponId)
{
    return (m_vanillaWeaponCount > 0)
               ? flatTableFindMutable(m_vanillaWeapons, weaponId, [](const WeaponSnapshotEntry& e) -> const QString& { return e.weaponId; })
               : nullptr;
}

void JsVanillaFastPaths::insertMovementSnapshot(const QString& movementId, VanillaMovementKind kind, const QJSValue& func)
{
    if (!func.isCallable())
    {
        return;
    }
    flatTableInsertFirst(
        m_vanillaMovements, m_vanillaMovementCount, movementId,
        [](const MovementSnapshotEntry& e) -> const QString& { return e.movementId; },
        [&movementId, kind, &func](std::uint64_t hash)
        {
            return MovementSnapshotEntry{movementId, hash, kind, func, true};
        });
}

const JsVanillaFastPaths::MovementSnapshotEntry* JsVanillaFastPaths::findMovementSnapshot(const QString& movementId) const
{
    return (m_vanillaMovementCount > 0)
               ? flatTableFind(m_vanillaMovements, movementId, [](const MovementSnapshotEntry& e) -> const QString& { return e.movementId; })
               : nullptr;
}

void JsVanillaFastPaths::insertConstIntSnapshot(std::vector<ConstIntSnapshotEntry>& table, std::size_t& count,
                                                const QString& objectId, qint32 value, const QJSValue& func)
{
    if (!func.isCallable())
    {
        return;
    }
    flatTableInsertFirst(
        table, count, objectId,
        [](const ConstIntSnapshotEntry& e) -> const QString& { return e.objectId; },
        [&objectId, value, &func](std::uint64_t hash)
        {
            return ConstIntSnapshotEntry{objectId, hash, value, func, true};
        });
}

const JsVanillaFastPaths::ConstIntSnapshotEntry* JsVanillaFastPaths::findConstIntSnapshot(
    const std::vector<ConstIntSnapshotEntry>& table, const QString& objectId) const
{
    return flatTableFind(table, objectId, [](const ConstIntSnapshotEntry& e) -> const QString& { return e.objectId; });
}

void JsVanillaFastPaths::onScriptLoaded(const QString& scriptPath, bool isModScript)
{
    if (!m_globalObject.isObject())
    {
        return;
    }
    const QString relKey = extractRelativeScriptKey(scriptPath);
    if (relKey.isEmpty())
    {
        return;
    }
    if (isModScript)
    {
        markModTouched(relKey);
        return;
    }
    if (isModTouched(relKey))
    {
        return;
    }

    if (relKey == QStringLiteral("general/unit.js"))
    {
        const QJSValue unitObj = m_globalObject.property(QStringLiteral("UNIT"));
        captureHandleOnce(m_unitUseTerrainDefense, unitObj, "useTerrainDefense");
        captureHandleOnce(m_unitUseTerrainHide, unitObj, "useTerrainHide");
        captureHandleOnce(m_unitGetUnitDamage, unitObj, "getUnitDamage");
        captureHandleOnce(m_unitGetTypeOfWeapon1, unitObj, "getTypeOfWeapon1");
        captureHandleOnce(m_unitGetTypeOfWeapon2, unitObj, "getTypeOfWeapon2");
        captureHandleOnce(m_unitCanUseWeapon, unitObj, "canUseWeapon");
        captureHandleOnce(m_unitCanAttackStealthedUnit, unitObj, "canAttackStealthedUnit");
        captureHandleOnce(m_unitTypeToGround, unitObj, "unitTypeToGround");
        captureHandleOnce(m_unitGetTransportUnits, unitObj, "getTransportUnits");
        captureHandleOnce(m_unitGetActions, unitObj, "getActions");
        return;
    }
    if (relKey == QStringLiteral("general/building.js"))
    {
        const QJSValue bldObj = m_globalObject.property(QStringLiteral("BUILDING"));
        captureHandleOnce(m_buildingGetDefense, bldObj, "getDefense");
        captureHandleOnce(m_buildingGetBaseIncome, bldObj, "getBaseIncome");
        captureHandleOnce(m_buildingGetActions, bldObj, "getActions");
        return;
    }
    if (relKey == QStringLiteral("general/weapon.js"))
    {
        const QJSValue wepObj = m_globalObject.property(QStringLiteral("WEAPON"));
        captureHandleOnce(m_weaponGetDamageFromTable, wepObj, "getDamageFromTable");
        captureHandleOnce(m_weaponCalculateDamage, wepObj, "calculateDamage");
        return;
    }
    if (relKey == QStringLiteral("general/movementtable.js"))
    {
        const QJSValue moveObj = m_globalObject.property(QStringLiteral("MOVEMENTTABLE"));
        captureHandleOnce(m_movementTableGetFromTable, moveObj, "getMovementpointsFromTable");
        return;
    }
    if (relKey == QStringLiteral("general/unitrankingsystem.js"))
    {
        const QJSValue rankObj = m_globalObject.property(QStringLiteral("UNITRANKINGSYSTEM"));
        captureHandleOnce(m_rankingGetMaxRang, rankObj, "getMaxRang");
        captureHandleOnce(m_rankingGetOffensiveBonus, rankObj, "getOffensiveBonus");
        captureHandleOnce(m_rankingGetDefensiveBonus, rankObj, "getDefensiveBonus");
        return;
    }
    if (relKey == QStringLiteral("actions/action_fire.js"))
    {
        const QJSValue fireObj = m_globalObject.property(QStringLiteral("ACTION_FIRE"));
        for (std::size_t i = 0; i < ACTION_FIRE_SLOT_COUNT; ++i)
        {
            captureHandleOnce(m_actionFireHandles[i], fireObj, ACTION_FIRE_METHOD_NAMES[i]);
        }
        return;
    }
    if (relKey == QStringLiteral("actions/action_capture.js"))
    {
        const QJSValue capObj = m_globalObject.property(QStringLiteral("ACTION_CAPTURE"));
        captureHandleOnce(m_actionCaptureGetCapturableBuildings, capObj, "getCapturableBuildings");
        return;
    }
    if (relKey == QStringLiteral("actions/action_missile.js"))
    {
        const QJSValue missileObj = m_globalObject.property(QStringLiteral("ACTION_MISSILE"));
        captureHandleOnce(m_actionMissileGetMissileBuildings, missileObj, "getMissileBuildings");
        return;
    }

    const qsizetype slashIdx = relKey.indexOf(QLatin1Char('/'));
    const qsizetype dotIdx = relKey.lastIndexOf(QLatin1Char('.'));
    if (slashIdx <= 0 || dotIdx <= slashIdx + 1)
    {
        return;
    }
    const QString category = relKey.left(slashIdx);
    const QString objId = relKey.mid(slashIdx + 1, dotIdx - slashIdx - 1).toUpper();

    if (category == QStringLiteral("weapons"))
    {
        for (const auto& spec : VANILLA_WEAPONS)
        {
            if (objId == QLatin1StringView(spec.weaponId))
            {
                const QJSValue wepObj = m_globalObject.property(objId);
                if (wepObj.isObject())
                {
                    insertWeaponSnapshot(objId, QString::fromLatin1(spec.tableOwnerId),
                                         wepObj.property(QStringLiteral("getBaseDamage")));
                }
                return;
            }
        }
        return;
    }
    if (category == QStringLiteral("movementtables"))
    {
        for (const auto& spec : VANILLA_MOVEMENTS)
        {
            if (objId == QLatin1StringView(spec.movementId))
            {
                const QJSValue moveObj = m_globalObject.property(objId);
                if (moveObj.isObject())
                {
                    insertMovementSnapshot(objId, spec.kind, moveObj.property(QStringLiteral("getMovementpoints")));
                }
                return;
            }
        }
        return;
    }
    if (category == QStringLiteral("terrain"))
    {
        for (std::size_t i = 0; i < BASE_TERRAIN_DEFENSE_COUNT; ++i)
        {
            if (objId == QLatin1StringView(BASE_TERRAIN_SPECS[i].objectId))
            {
                if (!m_baseTerrainDefense[i].func.isCallable())
                {
                    const QJSValue terrainObj = m_globalObject.property(objId);
                    if (terrainObj.isObject())
                    {
                        QJSValue defFn = terrainObj.property(QStringLiteral("getDefense"));
                        if (defFn.isCallable())
                        {
                            m_baseTerrainDefense[i] = {defFn, BASE_TERRAIN_SPECS[i].wasteDefense, BASE_TERRAIN_SPECS[i].normalDefense};
                        }
                    }
                }
                return;
            }
        }
        for (const auto& spec : VANILLA_TERRAIN_CONST_DEFS)
        {
            if (objId == QLatin1StringView(spec.objectId))
            {
                const QJSValue terrainObj = m_globalObject.property(objId);
                if (terrainObj.isObject())
                {
                    insertConstIntSnapshot(m_vanillaConstDefenses, m_vanillaConstDefenseCount,
                                           objId, spec.value, terrainObj.property(QStringLiteral("getDefense")));
                }
                return;
            }
        }
        return;
    }
    if (category == QStringLiteral("building"))
    {
        const QJSValue bldObj = m_globalObject.property(objId);
        if (!bldObj.isObject())
        {
            return;
        }
        for (const auto& spec : VANILLA_BUILDING_CONST_DEFS)
        {
            if (objId == QLatin1StringView(spec.objectId))
            {
                insertConstIntSnapshot(m_vanillaConstDefenses, m_vanillaConstDefenseCount,
                                       objId, spec.value, bldObj.property(QStringLiteral("getDefense")));
                break;
            }
        }
        for (const auto& spec : VANILLA_BUILDING_CONST_INCS)
        {
            if (objId == QLatin1StringView(spec.objectId))
            {
                insertConstIntSnapshot(m_vanillaConstIncomes, m_vanillaConstIncomeCount,
                                       objId, spec.value, bldObj.property(QStringLiteral("getBaseIncome")));
                break;
            }
        }
    }
}

bool JsVanillaFastPaths::isVanillaUnitUseTerrainDefense(const QJSValue& func) const
{
    return m_unitUseTerrainDefense.isCallable() && func.strictlyEquals(m_unitUseTerrainDefense);
}

bool JsVanillaFastPaths::isVanillaUnitUseTerrainHide(const QJSValue& func) const
{
    return m_unitUseTerrainHide.isCallable() && func.strictlyEquals(m_unitUseTerrainHide);
}

bool JsVanillaFastPaths::isVanillaUnitGetUnitDamage(const QJSValue& func) const
{
    return m_unitGetUnitDamage.isCallable() && func.strictlyEquals(m_unitGetUnitDamage);
}

bool JsVanillaFastPaths::isVanillaUnitGetTypeOfWeapon1(const QJSValue& func) const
{
    return m_unitGetTypeOfWeapon1.isCallable() && func.strictlyEquals(m_unitGetTypeOfWeapon1);
}

bool JsVanillaFastPaths::isVanillaUnitGetTypeOfWeapon2(const QJSValue& func) const
{
    return m_unitGetTypeOfWeapon2.isCallable() && func.strictlyEquals(m_unitGetTypeOfWeapon2);
}

bool JsVanillaFastPaths::isVanillaUnitCanUseWeapon(const QJSValue& func) const
{
    return m_unitCanUseWeapon.isCallable() && func.strictlyEquals(m_unitCanUseWeapon);
}

bool JsVanillaFastPaths::isVanillaUnitCanAttackStealthedUnit(const QJSValue& func)
{
    if (!m_unitCanAttackStealthedUnit.isCallable() || !m_unitTypeToGround.isCallable() ||
        !func.strictlyEquals(m_unitCanAttackStealthedUnit))
    {
        return false;
    }
    if (!m_unitTypeToGroundChecked)
    {
        const std::uint64_t startEpoch = m_cacheEpoch;
        const QJSValue unitObj = m_globalObject.property(QStringLiteral("UNIT"));
        const bool matches = unitObj.isObject() &&
                             unitObj.property(QStringLiteral("unitTypeToGround")).strictlyEquals(m_unitTypeToGround);
        if (m_cacheEpoch == startEpoch)
        {
            m_unitTypeToGroundChecked = true;
            m_unitTypeToGroundVanilla = matches;
        }
        return matches;
    }
    return m_unitTypeToGroundVanilla;
}

bool JsVanillaFastPaths::tryGetCompiledStringList(std::vector<StringListCacheEntry>& cache, std::uint32_t handle,
                                                  const QString& propName, bool splitStringByComma, QStringList& outList)
{
    if (m_pRegistry == nullptr || handle == JsObjectRef::INVALID_HANDLE)
    {
        return false;
    }
    if (handle < cache.size() && cache[handle].compiled)
    {
        outList = cache[handle].items;
        return true;
    }
    const std::uint64_t startEpoch = m_cacheEpoch;
    const QJSValue obj = m_pRegistry->resolveObjectHandleValue(handle);
    if (!obj.isObject())
    {
        return false;
    }
    const QJSValue prop = obj.property(propName);
    QStringList compiledList;
    if (splitStringByComma && prop.isString())
    {
        compiledList = prop.toString().split(QStringLiteral(","));
    }
    else
    {
        compiledList = Interpreter::toStringList(prop);
    }
    if (m_cacheEpoch == startEpoch)
    {
        if (handle >= cache.size())
        {
            cache.resize(static_cast<std::size_t>(handle) + 1);
        }
        cache[handle].items = compiledList;
        cache[handle].compiled = true;
    }
    outList = std::move(compiledList);
    return true;
}

bool JsVanillaFastPaths::tryGetUnitTransportList(const QJSValue& func, JsObjectRef& unitRef,
                                                 const QString& unitId, QStringList& outList)
{
    if (!m_unitGetTransportUnits.isCallable() || !func.strictlyEquals(m_unitGetTransportUnits) || m_pRegistry == nullptr)
    {
        return false;
    }
    const std::uint32_t handle = unitRef.resolve(*m_pRegistry, unitId);
    return tryGetCompiledStringList(m_transportLists, handle, QStringLiteral("transportList"), false, outList);
}

bool JsVanillaFastPaths::tryGetUnitActionList(const QJSValue& func, JsObjectRef& unitRef,
                                              const QString& unitId, QStringList& outList)
{
    if (!m_unitGetActions.isCallable() || !func.strictlyEquals(m_unitGetActions) || m_pRegistry == nullptr)
    {
        return false;
    }
    const std::uint32_t handle = unitRef.resolve(*m_pRegistry, unitId);
    return tryGetCompiledStringList(m_actionLists, handle, QStringLiteral("actionList"), true, outList);
}

bool JsVanillaFastPaths::tryGetBuildingActionList(const QJSValue& func, JsObjectRef& buildingRef,
                                                  const QString& buildingId, QStringList& outList)
{
    if (!m_buildingGetActions.isCallable() || !func.strictlyEquals(m_buildingGetActions) || m_pRegistry == nullptr)
    {
        return false;
    }
    const std::uint32_t handle = buildingRef.resolve(*m_pRegistry, buildingId);
    return tryGetCompiledStringList(m_actionLists, handle, QStringLiteral("actionList"), true, outList);
}

bool JsVanillaFastPaths::tryIsCaptureBuilding(const QJSValue& func, const QString& buildingId, bool& outCapturable)
{
    if (!m_actionCaptureGetCapturableBuildings.isCallable() || !func.strictlyEquals(m_actionCaptureGetCapturableBuildings))
    {
        return false;
    }
    if (!m_capturableBuildingsCompiled)
    {
        const std::uint64_t startEpoch = m_cacheEpoch;
        const QJSValue capObj = m_globalObject.property(QStringLiteral("ACTION_CAPTURE"));
        bool valid = false;
        QStringList compiled;
        if (capObj.isObject())
        {
            const QJSValue listProp = capObj.property(QStringLiteral("capturableBuildings"));
            if (listProp.isArray() || listProp.isString() || listProp.isObject())
            {
                compiled = Interpreter::toStringList(listProp);
                valid = true;
            }
        }
        if (m_cacheEpoch == startEpoch)
        {
            m_capturableBuildingsCompiled = true;
            m_capturableBuildingsValid = valid;
            m_capturableBuildings = compiled;
        }
        if (!valid)
        {
            return false;
        }
        outCapturable = compiled.contains(buildingId);
        return true;
    }
    if (!m_capturableBuildingsValid)
    {
        return false;
    }
    outCapturable = m_capturableBuildings.contains(buildingId);
    return true;
}

bool JsVanillaFastPaths::tryIsMissileBuilding(const QJSValue& func, const QString& buildingId, bool& outMissile) const
{
    if (!m_actionMissileGetMissileBuildings.isCallable() || !func.strictlyEquals(m_actionMissileGetMissileBuildings))
    {
        return false;
    }
    outMissile = (buildingId == QStringLiteral("SILO_ROCKET"));
    return true;
}

bool JsVanillaFastPaths::isTerrainBaseWaste(std::uint32_t terrainHandle)
{
    if (terrainHandle < m_terrainIsWaste.size() && m_terrainIsWaste[terrainHandle] != WasteFlag::Unresolved)
    {
        return m_terrainIsWaste[terrainHandle] == WasteFlag::IsWaste;
    }
    const std::uint64_t startEpoch = m_cacheEpoch;
    const QJSValue terrainObj = m_pRegistry->resolveObjectHandleValue(terrainHandle);
    bool isWaste = false;
    if (terrainObj.isObject())
    {
        const QJSValue baseProp = terrainObj.property(QStringLiteral("baseTerrainId"));
        isWaste = baseProp.isString() && (baseProp.toString() == QStringLiteral("WASTE"));
    }
    if (m_cacheEpoch == startEpoch)
    {
        if (terrainHandle >= m_terrainIsWaste.size())
        {
            m_terrainIsWaste.resize(static_cast<std::size_t>(terrainHandle) + 1, WasteFlag::Unresolved);
        }
        m_terrainIsWaste[terrainHandle] = isWaste ? WasteFlag::IsWaste : WasteFlag::NotWaste;
    }
    return isWaste;
}

bool JsVanillaFastPaths::tryGetTerrainBaseDefense(const QJSValue& func, JsObjectRef& terrainRef,
                                                  const QString& terrainId, qint32& outDefense)
{
    if (m_pRegistry == nullptr)
    {
        return false;
    }
    const std::uint32_t handle = terrainRef.resolve(*m_pRegistry, terrainId);
    if (handle == JsObjectRef::INVALID_HANDLE)
    {
        return false;
    }
    if (handle < m_terrainDefenseByHandle.size())
    {
        const CachedIntResult cached = m_terrainDefenseByHandle[handle];
        if (cached.state == CachedIntState::Value)
        {
            outDefense = cached.value;
            return true;
        }
        if (cached.state == CachedIntState::Fallback)
        {
            return false;
        }
    }

    const std::uint64_t startEpoch = m_cacheEpoch;
    CachedIntResult resolved{CachedIntState::Fallback, 0};
    for (const auto& baseSpec : m_baseTerrainDefense)
    {
        if (baseSpec.func.isCallable() && func.strictlyEquals(baseSpec.func))
        {
            resolved = {CachedIntState::Value, isTerrainBaseWaste(handle) ? baseSpec.wasteDefense : baseSpec.normalDefense};
            break;
        }
    }
    if (resolved.state == CachedIntState::Fallback)
    {
        if (const ConstIntSnapshotEntry* pEntry = findConstIntSnapshot(m_vanillaConstDefenses, terrainId);
            pEntry != nullptr && func.strictlyEquals(pEntry->func))
        {
            resolved = {CachedIntState::Value, pEntry->value};
        }
    }
    if (m_cacheEpoch == startEpoch)
    {
        if (handle >= m_terrainDefenseByHandle.size())
        {
            m_terrainDefenseByHandle.resize(static_cast<std::size_t>(handle) + 1);
        }
        m_terrainDefenseByHandle[handle] = resolved;
    }
    if (resolved.state == CachedIntState::Value)
    {
        outDefense = resolved.value;
        return true;
    }
    return false;
}

bool JsVanillaFastPaths::tryGetBuildingBaseDefense(const QJSValue& func, JsObjectRef& buildingRef,
                                                   const QString& buildingId, qint32& outDefense)
{
    if (m_pRegistry == nullptr)
    {
        return false;
    }
    const std::uint32_t handle = buildingRef.resolve(*m_pRegistry, buildingId);
    if (handle == JsObjectRef::INVALID_HANDLE)
    {
        return false;
    }
    if (handle < m_buildingDefenseByHandle.size())
    {
        const CachedIntResult cached = m_buildingDefenseByHandle[handle];
        if (cached.state == CachedIntState::Value)
        {
            outDefense = cached.value;
            return true;
        }
        if (cached.state == CachedIntState::Fallback)
        {
            return false;
        }
    }

    CachedIntResult resolved{CachedIntState::Fallback, 0};
    if (m_buildingGetDefense.isCallable() && func.strictlyEquals(m_buildingGetDefense))
    {
        resolved = {CachedIntState::Value, BUILDING_DEFAULT_DEFENSE};
    }
    else if (const ConstIntSnapshotEntry* pEntry = findConstIntSnapshot(m_vanillaConstDefenses, buildingId);
             pEntry != nullptr && func.strictlyEquals(pEntry->func))
    {
        resolved = {CachedIntState::Value, pEntry->value};
    }
    if (handle >= m_buildingDefenseByHandle.size())
    {
        m_buildingDefenseByHandle.resize(static_cast<std::size_t>(handle) + 1);
    }
    m_buildingDefenseByHandle[handle] = resolved;
    if (resolved.state == CachedIntState::Value)
    {
        outDefense = resolved.value;
        return true;
    }
    return false;
}

bool JsVanillaFastPaths::tryGetBuildingBaseIncome(const QJSValue& func, JsObjectRef& buildingRef,
                                                  const QString& buildingId, quint32& outIncome)
{
    if (m_pRegistry == nullptr)
    {
        return false;
    }
    const std::uint32_t handle = buildingRef.resolve(*m_pRegistry, buildingId);
    if (handle == JsObjectRef::INVALID_HANDLE)
    {
        return false;
    }
    if (handle < m_buildingIncomeByHandle.size())
    {
        const CachedIntResult cached = m_buildingIncomeByHandle[handle];
        if (cached.state == CachedIntState::Value)
        {
            outIncome = static_cast<quint32>(cached.value);
            return true;
        }
        if (cached.state == CachedIntState::Fallback)
        {
            return false;
        }
    }

    CachedIntResult resolved{CachedIntState::Fallback, 0};
    if (m_buildingGetBaseIncome.isCallable() && func.strictlyEquals(m_buildingGetBaseIncome))
    {
        resolved = {CachedIntState::Value, static_cast<qint32>(BUILDING_DEFAULT_INCOME)};
    }
    else if (const ConstIntSnapshotEntry* pEntry = findConstIntSnapshot(m_vanillaConstIncomes, buildingId);
             pEntry != nullptr && func.strictlyEquals(pEntry->func))
    {
        resolved = {CachedIntState::Value, pEntry->value};
    }
    if (handle >= m_buildingIncomeByHandle.size())
    {
        m_buildingIncomeByHandle.resize(static_cast<std::size_t>(handle) + 1);
    }
    m_buildingIncomeByHandle[handle] = resolved;
    if (resolved.state == CachedIntState::Value)
    {
        outIncome = static_cast<quint32>(resolved.value);
        return true;
    }
    return false;
}

bool JsVanillaFastPaths::isVanillaWeaponGetDamageFromTable()
{
    if (!m_weaponGetDamageFromTable.isCallable())
    {
        return false;
    }
    if (!m_weaponGetDamageFromTableChecked)
    {
        const std::uint64_t startEpoch = m_cacheEpoch;
        const QJSValue wepObj = m_globalObject.property(QStringLiteral("WEAPON"));
        const bool matches = wepObj.isObject() &&
                             wepObj.property(QStringLiteral("getDamageFromTable")).strictlyEquals(m_weaponGetDamageFromTable);
        if (m_cacheEpoch == startEpoch)
        {
            m_weaponGetDamageFromTableChecked = true;
            m_weaponGetDamageFromTableVanilla = matches;
        }
        return matches;
    }
    return m_weaponGetDamageFromTableVanilla;
}

bool JsVanillaFastPaths::isVanillaMovementTableGetFromTable()
{
    if (!m_movementTableGetFromTable.isCallable())
    {
        return false;
    }
    if (!m_movementGetFromTableChecked)
    {
        const std::uint64_t startEpoch = m_cacheEpoch;
        const QJSValue moveObj = m_globalObject.property(QStringLiteral("MOVEMENTTABLE"));
        const bool matches = moveObj.isObject() &&
                             moveObj.property(QStringLiteral("getMovementpointsFromTable")).strictlyEquals(m_movementTableGetFromTable);
        if (m_cacheEpoch == startEpoch)
        {
            m_movementGetFromTableChecked = true;
            m_movementGetFromTableVanilla = matches;
        }
        return matches;
    }
    return m_movementGetFromTableVanilla;
}

void JsVanillaFastPaths::insertStringDoubleFirst(StringDoubleTable& table, const QString& key, double value)
{
    flatTableInsertFirst(
        table.entries, table.count, key,
        [](const StringDoubleEntry& e) -> const QString& { return e.key; },
        [&key, value](std::uint64_t hash) { return StringDoubleEntry{key, hash, value, true}; });
}

bool JsVanillaFastPaths::lookupStringDouble(const StringDoubleTable& table, const QString& key, double& outValue)
{
    if (table.count == 0)
    {
        return false;
    }
    if (const StringDoubleEntry* pEntry = flatTableFind(table.entries, key, [](const StringDoubleEntry& e) -> const QString& { return e.key; });
        pEntry != nullptr)
    {
        outValue = pEntry->value;
        return true;
    }
    return false;
}

bool JsVanillaFastPaths::compilePairArrayTable(const QJSValue& arrayVal, StringDoubleTable& outTable) const
{
    outTable.entries.clear();
    outTable.count = 0;
    outTable.compiled = true;
    outTable.valid = false;
    if (!arrayVal.isArray())
    {
        return false;
    }
    const quint32 len = arrayVal.property(QStringLiteral("length")).toUInt();
    std::size_t capacity = INITIAL_TABLE_CAPACITY;
    while (capacity * LOAD_NUMERATOR <= static_cast<std::size_t>(len + 1) * LOAD_DENOMINATOR)
    {
        capacity *= 2;
    }
    outTable.entries.resize(capacity);
    for (quint32 i = 0; i < len; ++i)
    {
        const QJSValue row = arrayVal.property(i);
        if (!row.isArray())
        {
            return false;
        }
        const QJSValue keyVal = row.property(0);
        const QJSValue numVal = row.property(1);
        if (!keyVal.isString() || !numVal.isNumber())
        {
            return false;
        }
        insertStringDoubleFirst(outTable, keyVal.toString(), numVal.toNumber());
    }
    outTable.valid = true;
    return true;
}

bool JsVanillaFastPaths::tryGetWeaponBaseDamage(const QJSValue& func, const QString& weaponId,
                                                Unit* pDefender, double& outDamage)
{
    if (pDefender == nullptr || m_pRegistry == nullptr)
    {
        return false;
    }
    WeaponSnapshotEntry* pSnap = findWeaponSnapshotMutable(weaponId);
    if (pSnap == nullptr || !func.strictlyEquals(pSnap->func) || !isVanillaWeaponGetDamageFromTable())
    {
        return false;
    }
    const QString tableOwnerId = pSnap->tableOwnerId;
    // Resolve unitDamageId before compiling/indexing so any JS side effect inside getUnitDamageID cannot invalidate ownerHandle.
    const QString unitDamageId = pDefender->getUnitDamageID();
    if (pSnap->ownerHandleEpoch != m_cacheEpoch || pSnap->ownerHandle == JsObjectRef::INVALID_HANDLE)
    {
        pSnap->ownerHandle = m_pRegistry->resolveObjectHandle(tableOwnerId);
        pSnap->ownerHandleEpoch = m_cacheEpoch;
    }
    const std::uint32_t ownerHandle = pSnap->ownerHandle;
    if (ownerHandle == JsObjectRef::INVALID_HANDLE)
    {
        return false;
    }
    if (ownerHandle >= m_damageTables.size() || !m_damageTables[ownerHandle].compiled)
    {
        const std::uint64_t startEpoch = m_cacheEpoch;
        const QJSValue ownerObj = m_pRegistry->resolveObjectHandleValue(ownerHandle);
        StringDoubleTable localTable;
        localTable.compiled = true;
        if (ownerObj.isObject())
        {
            compilePairArrayTable(ownerObj.property(QStringLiteral("damageTable")), localTable);
        }
        if (m_cacheEpoch == startEpoch)
        {
            if (ownerHandle >= m_damageTables.size())
            {
                m_damageTables.resize(static_cast<std::size_t>(ownerHandle) + 1);
            }
            m_damageTables[ownerHandle] = std::move(localTable);
        }
        else
        {
            if (!localTable.valid)
            {
                return false;
            }
            double dmg = -1.0;
            if (lookupStringDouble(localTable, unitDamageId, dmg))
            {
                outDamage = dmg;
                return true;
            }
            outDamage = static_cast<double>(pDefender->getUnitDamage(tableOwnerId));
            return true;
        }
    }
    if (!m_damageTables[ownerHandle].valid)
    {
        return false;
    }
    double dmg = -1.0;
    if (lookupStringDouble(m_damageTables[ownerHandle], unitDamageId, dmg))
    {
        outDamage = dmg;
        return true;
    }
    outDamage = static_cast<double>(pDefender->getUnitDamage(tableOwnerId));
    return true;
}

bool JsVanillaFastPaths::tryGetMovementPoints(const QJSValue& func, JsObjectRef* pMoveRef, const QString& movementId,
                                              Terrain* pTerrain, Terrain* pCurrentTerrain, Unit* pUnit, qint32& outCost)
{
    if (pTerrain == nullptr || pCurrentTerrain == nullptr || m_pRegistry == nullptr)
    {
        return false;
    }
    const std::uint32_t moveHandle = (pMoveRef != nullptr)
                                         ? pMoveRef->resolve(*m_pRegistry, movementId)
                                         : m_pRegistry->resolveObjectHandle(movementId);
    if (moveHandle == JsObjectRef::INVALID_HANDLE)
    {
        return false;
    }
    const MovementSnapshotEntry* pSnap = nullptr;
    if (moveHandle < m_movementMetaByHandle.size() && m_movementMetaByHandle[moveHandle].resolved)
    {
        pSnap = m_movementMetaByHandle[moveHandle].snap;
    }
    else
    {
        pSnap = findMovementSnapshot(movementId);
        if (moveHandle >= m_movementMetaByHandle.size())
        {
            m_movementMetaByHandle.resize(static_cast<std::size_t>(moveHandle) + 1);
        }
        m_movementMetaByHandle[moveHandle] = {pSnap, true};
    }
    if (pSnap == nullptr || !func.strictlyEquals(pSnap->func) || !isVanillaMovementTableGetFromTable())
    {
        return false;
    }
    const VanillaMovementKind kind = pSnap->kind;

    if (moveHandle >= m_movementTables.size() || !m_movementTables[moveHandle].compiled)
    {
        const std::uint64_t startEpoch = m_cacheEpoch;
        const QJSValue moveObj = m_pRegistry->resolveObjectHandleValue(moveHandle);
        StringDoubleTable localTable;
        localTable.compiled = true;
        if (moveObj.isObject())
        {
            compilePairArrayTable(moveObj.property(QStringLiteral("movementpointsTable")), localTable);
        }
        if (m_cacheEpoch == startEpoch)
        {
            if (moveHandle >= m_movementTables.size())
            {
                m_movementTables.resize(static_cast<std::size_t>(moveHandle) + 1);
            }
            m_movementTables[moveHandle] = std::move(localTable);
        }
        else
        {
            return false;
        }
    }
    if (!m_movementTables[moveHandle].valid)
    {
        return false;
    }

    const StringDoubleTable& moveTable = m_movementTables[moveHandle];
    const QString id = pTerrain->getID();
    GameMap* pMap = pCurrentTerrain->getMap();

    switch (kind)
    {
        case VanillaMovementKind::LandStandard:
        {
            if (isAllyGateOrFortHq(id))
            {
                outCost = allyGateMoveCost(pTerrain, pUnit);
                return true;
            }
            if (id == QStringLiteral("OILRIG"))
            {
                outCost = !isSeaOrLake(pTerrain->getTerrainID()) ? 1 : -1;
                return true;
            }
            double cost = -1.0;
            outCost = lookupStringDouble(moveTable, id, cost) ? static_cast<qint32>(cost) : -1;
            return true;
        }
        case VanillaMovementKind::Air:
        {
            if (isAllyGateOrFortHq(id))
            {
                outCost = allyGateMoveCost(pTerrain, pUnit);
                return true;
            }
            double cost = -1.0;
            outCost = lookupStringDouble(moveTable, id, cost) ? static_cast<qint32>(cost) : -1;
            return true;
        }
        case VanillaMovementKind::TableOnly:
        {
            double cost = -1.0;
            outCost = lookupStringDouble(moveTable, id, cost) ? static_cast<qint32>(cost) : -1;
            return true;
        }
        case VanillaMovementKind::ShipAndBoat:
        case VanillaMovementKind::SmallBoat:
        {
            const bool shipBridges = (pMap != nullptr) ? pMap->getGameRules()->getShipBridges() : true;
            if (shipBridges && id == QStringLiteral("BRIDGE"))
            {
                const QString baseId = pTerrain->getBaseTerrainID();
                if (isSeaOrLake(baseId) ||
                    (kind == VanillaMovementKind::SmallBoat &&
                     pTerrain->getBaseTerrain(QStringLiteral("RIVER"), true) != nullptr))
                {
                    outCost = 1;
                    return true;
                }
            }
            else if (id == QStringLiteral("OILRIG"))
            {
                outCost = isSeaOrLake(pTerrain->getTerrainID()) ? 1 : -1;
                return true;
            }
            double cost = -1.0;
            outCost = lookupStringDouble(moveTable, id, cost) ? static_cast<qint32>(cost) : -1;
            return true;
        }
        case VanillaMovementKind::Hovercraft:
        {
            if (isAllyGateOrFortHq(id))
            {
                outCost = allyGateMoveCost(pTerrain, pUnit);
                return true;
            }
            double tableCost = -1.0;
            const qint32 costs = lookupStringDouble(moveTable, id, tableCost) ? static_cast<qint32>(tableCost) : -1;
            const QString baseId = pTerrain->getBaseTerrainID();
            const QString currentBaseId = pCurrentTerrain->getBaseTerrainID();
            const QString currentId = pCurrentTerrain->getID();
            if (baseId == QStringLiteral("LAKE") ||
                currentBaseId == QStringLiteral("LAKE") ||
                currentId == QStringLiteral("BEACH"))
            {
                outCost = costs;
                return true;
            }
            const qint32 currentGroup = pCurrentTerrain->getTerrainGroup();
            const qint32 targetGroup = pTerrain->getTerrainGroup();
            if (currentGroup == 0 && pMap != nullptr)
            {
                bool valid = false;
                const qint32 tx = pTerrain->getX();
                const qint32 ty = pTerrain->getY();
                for (const auto& [dx, dy] : HOVERCRAFT_CIRCLE_OFFSETS)
                {
                    const qint32 nx = tx + dx;
                    const qint32 ny = ty + dy;
                    if (pMap->onMap(nx, ny))
                    {
                        Terrain* pAreaTerrain = pMap->getTerrain(nx, ny);
                        if (pAreaTerrain->getTerrainGroup() > 0 ||
                            pAreaTerrain->getID() == QStringLiteral("BEACH"))
                        {
                            valid = true;
                            break;
                        }
                    }
                }
                if (!valid)
                {
                    outCost = -1;
                    return true;
                }
            }
            if (currentGroup == targetGroup)
            {
                outCost = costs;
                return true;
            }
            if (currentGroup == 0 || targetGroup == 0)
            {
                outCost = (isHovercraftCrossable(id) || isHovercraftCrossable(currentId)) ? costs : -1;
                return true;
            }
            outCost = costs;
            return true;
        }
    }
    return false;
}

bool JsVanillaFastPaths::tryGetUnitRankingMaxRang(const QJSValue& func, qint32& outMaxRang) const
{
    if (!m_rankingGetMaxRang.isCallable() || !func.strictlyEquals(m_rankingGetMaxRang))
    {
        return false;
    }
    outMaxRang = RANKING_MAX_RANG;
    return true;
}

namespace
{
    template <typename ValueVec>
    bool readRankingBonusArray(const QJSValue& arr, ValueVec& dst)
    {
        if (!arr.isArray())
        {
            return false;
        }
        const quint32 len = arr.property(QStringLiteral("length")).toUInt();
        dst.resize(len);
        for (quint32 i = 0; i < len; ++i)
        {
            const QJSValue elem = arr.property(i);
            dst[i] = {elem.isNumber() ? elem.toNumber() : 0.0, elem.isNumber()};
        }
        return true;
    }
}

bool JsVanillaFastPaths::ensureRankingCompiled()
{
    if (m_rankingCompiled)
    {
        return true;
    }
    const std::uint64_t startEpoch = m_cacheEpoch;
    const QJSValue rankObj = m_globalObject.property(QStringLiteral("UNITRANKINGSYSTEM"));
    bool offValid = false;
    bool defValid = false;
    std::vector<RankBonusValue> offList;
    std::vector<RankBonusValue> defList;
    if (rankObj.isObject())
    {
        offValid = readRankingBonusArray(rankObj.property(QStringLiteral("offensiveBonus")), offList);
        defValid = readRankingBonusArray(rankObj.property(QStringLiteral("defensiveBonus")), defList);
    }
    if (m_cacheEpoch == startEpoch)
    {
        m_rankingCompiled = true;
        m_rankingOffensiveValid = offValid;
        m_rankingDefensiveValid = defValid;
        m_rankingOffensiveBonus = std::move(offList);
        m_rankingDefensiveBonus = std::move(defList);
        return true;
    }
    return false;
}

bool JsVanillaFastPaths::tryGetUnitRankingBonus(const QJSValue& func, const QJSValue& expectedFunc,
                                                bool isOffensive, qint32 rank, qint32& outBonus)
{
    if (!expectedFunc.isCallable() || !func.strictlyEquals(expectedFunc))
    {
        return false;
    }
    if (rank < 0)
    {
        outBonus = RANKING_CO_BONUS;
        return true;
    }
    if (!ensureRankingCompiled())
    {
        return false;
    }
    const bool valid = isOffensive ? m_rankingOffensiveValid : m_rankingDefensiveValid;
    if (!valid)
    {
        return false;
    }
    const auto& bonusList = isOffensive ? m_rankingOffensiveBonus : m_rankingDefensiveBonus;
    const std::size_t idx = static_cast<std::size_t>(rank);
    outBonus = (idx < bonusList.size() && bonusList[idx].isNumber)
                   ? static_cast<qint32>(bonusList[idx].value)
                   : 0;
    return true;
}

bool JsVanillaFastPaths::tryGetUnitRankingOffensiveBonus(const QJSValue& func, qint32 rank, qint32& outBonus)
{
    return tryGetUnitRankingBonus(func, m_rankingGetOffensiveBonus, true, rank, outBonus);
}

bool JsVanillaFastPaths::tryGetUnitRankingDefensiveBonus(const QJSValue& func, qint32 rank, qint32& outBonus)
{
    return tryGetUnitRankingBonus(func, m_rankingGetDefensiveBonus, false, rank, outBonus);
}

bool JsVanillaFastPaths::isActionFireVanilla()
{
    if (m_pInterpreter == nullptr || m_pRegistry == nullptr)
    {
        return false;
    }
    for (const auto& handle : m_actionFireHandles)
    {
        if (!handle.isCallable())
        {
            return false;
        }
    }
    if (!m_actionFireChecked)
    {
        const std::uint64_t startEpoch = m_cacheEpoch;
        const QJSValue fireObj = m_globalObject.property(QStringLiteral("ACTION_FIRE"));
        bool allMatch = fireObj.isObject();
        if (allMatch)
        {
            for (std::size_t i = 0; i < ACTION_FIRE_SLOT_COUNT; ++i)
            {
                if (!fireObj.property(QString::fromLatin1(ACTION_FIRE_METHOD_NAMES[i])).strictlyEquals(m_actionFireHandles[i]))
                {
                    allMatch = false;
                    break;
                }
            }
        }
        if (m_cacheEpoch == startEpoch)
        {
            m_actionFireChecked = true;
            m_actionFireVanilla = allMatch;
        }
        return allMatch;
    }
    return m_actionFireVanilla;
}

QRectF JsVanillaFastPaths::evalActionFireCalcBattleDamage(GameMap* pMap, GameAction* pAction,
                                                          qint32 x, qint32 y, GameEnums::LuckDamageMode luckMode)
{
    Unit* pAttacker = pAction->getTargetUnit();
    const QPoint atkPos = pAction->getActionTarget();
    return evalActionFireCalcBattleDamage4(pMap, pAction, pAttacker, 0.0, atkPos.x(), atkPos.y(),
                                           nullptr, x, y, 0.0, luckMode, luckMode, false, false, false);
}

QRectF JsVanillaFastPaths::evalActionFireCalcBattleDamage3(GameMap* pMap, GameAction* pAction, Unit* pAttacker,
                                                           qint32 atkPosX, qint32 atkPosY, Unit* pDefender,
                                                           qint32 x, qint32 y,
                                                           GameEnums::LuckDamageMode luckModeAtk,
                                                           GameEnums::LuckDamageMode luckModeDef,
                                                           bool ignoreOutOfVisionRange, bool fastInaccurate)
{
    // Match ACTION_FIRE.calcBattleDamage3 exactly: forwards 0 for both taken-damage arguments.
    return evalActionFireCalcBattleDamage4(pMap, pAction, pAttacker, 0.0, atkPosX, atkPosY,
                                           pDefender, x, y, 0.0, luckModeAtk, luckModeDef,
                                           ignoreOutOfVisionRange, false, fastInaccurate);
}

QRectF JsVanillaFastPaths::evalActionFireCalcBattleDamage4(GameMap* pMap, GameAction* pAction, Unit* pAttacker,
                                                           double attackerTakenDamage, qint32 atkPosX, qint32 atkPosY,
                                                           Unit* pDefender, qint32 x, qint32 y, double defenderTakenDamage,
                                                           GameEnums::LuckDamageMode luckMode,
                                                           GameEnums::LuckDamageMode luckModeDefender,
                                                           bool ignoreOutOfVisionRange, bool fast, bool fastInaccurate)
{
    double rx = -1.0;
    double ry = -1.0;
    double rw = -1.0;
    double rh = -1.0;
    if (pMap != nullptr && pMap->onMap(x, y))
    {
        Unit* pUnit = pAttacker;
        const QPoint actionTargetField(atkPosX, atkPosY);
        Terrain* pDefTerrain = pMap->getTerrain(x, y);
        Building* pDefBuilding = pDefTerrain->getBuilding();
        Unit* pDefUnit = (pDefender != nullptr) ? pDefender : pDefTerrain->getUnit();
        if (pDefUnit != nullptr)
        {
            if (pAction == nullptr ||
                fastInaccurate ||
                pUnit->isAttackable(pDefUnit, ignoreOutOfVisionRange, actionTargetField))
            {
                const bool canCounter = fastInaccurate ||
                                        (pDefUnit->isAttackable(pUnit, true, actionTargetField, true) &&
                                         pDefUnit->canCounterAttack(pAction, QPoint(x, y), pAttacker, actionTargetField, luckMode));
                if (canCounter)
                {
                    const QPoint defPos = pDefUnit->getPosition();
                    bool defFirstStrike = false;
                    bool atkFirstStrike = false;
                    if (!fastInaccurate)
                    {
                        defFirstStrike = pDefUnit->getFirstStrike(defPos, pAttacker, true, actionTargetField);
                        atkFirstStrike = pAttacker->getFirstStrike(actionTargetField, pDefUnit, false, defPos);
                    }
                    if (defFirstStrike && !atkFirstStrike)
                    {
                        if (!fast)
                        {
                            evalDefenderWeaponDamage(pMap, pAction, pUnit, attackerTakenDamage, actionTargetField,
                                                     pDefUnit, x, y, defenderTakenDamage, luckModeDefender,
                                                     rw, rh, GameEnums::AttackRangeCheck_All, fastInaccurate);
                        }
                        evalAttackerWeaponDamage(pMap, pAction, pUnit, rw + attackerTakenDamage, actionTargetField,
                                                 pDefUnit, x, y, defenderTakenDamage, luckMode,
                                                 rx, ry, GameEnums::AttackRangeCheck_All, fast, fastInaccurate);
                    }
                    else
                    {
                        evalAttackerWeaponDamage(pMap, pAction, pUnit, attackerTakenDamage, actionTargetField,
                                                 pDefUnit, x, y, defenderTakenDamage, luckMode,
                                                 rx, ry, GameEnums::AttackRangeCheck_All, fast, fastInaccurate);
                        if (!fast)
                        {
                            evalDefenderWeaponDamage(pMap, pAction, pUnit, attackerTakenDamage, actionTargetField,
                                                     pDefUnit, x, y, rx + defenderTakenDamage, luckModeDefender,
                                                     rw, rh, GameEnums::AttackRangeCheck_All, fastInaccurate);
                        }
                    }
                }
                else
                {
                    evalAttackerWeaponDamage(pMap, pAction, pUnit, attackerTakenDamage, actionTargetField,
                                             pDefUnit, x, y, defenderTakenDamage, luckMode,
                                             rx, ry, GameEnums::AttackRangeCheck_All, fast, fastInaccurate);
                }
            }
        }
        else
        {
            if ((pDefBuilding != nullptr && pDefBuilding->getHp() > 0 &&
                 pDefBuilding->getIsAttackable(x, y) && pUnit->getOwner() != nullptr &&
                 pUnit->getOwner()->isEnemy(pDefBuilding->getOwner())) ||
                pDefTerrain->getHp() > 0)
            {
                double dmg1 = -1.0;
                double dmg2 = -1.0;
                const QString w1 = pUnit->getWeapon1ID();
                if (pUnit->hasAmmo1() && !w1.isEmpty() && pUnit->canAttackWithWeapon(0, atkPosX, atkPosY, x, y))
                {
                    dmg1 = evalEnviromentDamage(pMap, pAction, pUnit, w1, actionTargetField,
                                                QPoint(x, y), pDefTerrain->getID(), luckMode);
                }
                const QString w2 = pUnit->getWeapon2ID();
                if (pUnit->hasAmmo2() && !w2.isEmpty() && pUnit->canAttackWithWeapon(1, atkPosX, atkPosY, x, y))
                {
                    dmg2 = evalEnviromentDamage(pMap, pAction, pUnit, w2, actionTargetField,
                                                QPoint(x, y), pDefTerrain->getID(), luckMode);
                }
                if (dmg1 > 0.0 || dmg2 > 0.0)
                {
                    if (dmg1 >= dmg2)
                    {
                        rx = dmg1;
                        ry = 0.0;
                    }
                    else
                    {
                        rx = dmg2;
                        ry = 1.0;
                    }
                }
            }
        }
    }
    return QRectF(rx, ry, rw, rh);
}

double JsVanillaFastPaths::resolveWeaponBaseDamage(GameMap* pMap, const QString& weaponId, Unit* pTarget)
{
    if (QJSValue func = m_pInterpreter->tryResolveSlot(weaponId, JsCallbackId::GetBaseDamage);
        func.isCallable())
    {
        double dmg = -1.0;
        if (tryGetWeaponBaseDamage(func, weaponId, pTarget, dmg))
        {
            return dmg;
        }
        (void)GameMap::getMapJsThis(pMap);
        QJSValue erg = m_pInterpreter->invokeResolved(func, JsThis::getJsThis(pTarget));
        if (erg.isNumber())
        {
            return erg.toNumber();
        }
    }
    return -1.0;
}

void JsVanillaFastPaths::evalAttackerWeaponDamage(GameMap* pMap, GameAction* pAction, Unit* pUnit,
                                                  double attackerTakenDamage, const QPoint& actionTargetField,
                                                  Unit* pDefUnit, qint32 x, qint32 y, double defenderTakenDamage,
                                                  GameEnums::LuckDamageMode luckMode, double& rx, double& ry,
                                                  GameEnums::AttackRangeCheck rangeCheck, bool fast, bool fastInaccurate)
{
    Q_UNUSED(defenderTakenDamage);
    double baseDamage1 = -1.0;
    double baseDamage2 = -1.0;
    const QString weaponId1 = pUnit->getWeapon1ID();
    if (pUnit->hasAmmo1() && !weaponId1.isEmpty() &&
        pUnit->canAttackWithWeapon(0, actionTargetField.x(), actionTargetField.y(), x, y, rangeCheck))
    {
        baseDamage1 = resolveWeaponBaseDamage(pMap, weaponId1, pDefUnit);
    }
    const QString weaponId2 = pUnit->getWeapon2ID();
    if (pUnit->hasAmmo2() && !weaponId2.isEmpty() &&
        pUnit->canAttackWithWeapon(1, actionTargetField.x(), actionTargetField.y(), x, y, rangeCheck))
    {
        baseDamage2 = resolveWeaponBaseDamage(pMap, weaponId2, pDefUnit);
    }

    if (baseDamage1 >= 0.0 || baseDamage2 >= 0.0)
    {
        if (baseDamage1 >= baseDamage2)
        {
            rx = fast ? baseDamage1
                      : evalAttackerDamage(pMap, pAction, pUnit, weaponId1, attackerTakenDamage,
                                           actionTargetField, pDefUnit, luckMode, fastInaccurate);
            ry = 0.0;
        }
        else
        {
            rx = fast ? baseDamage2
                      : evalAttackerDamage(pMap, pAction, pUnit, weaponId2, attackerTakenDamage,
                                           actionTargetField, pDefUnit, luckMode, fastInaccurate);
            ry = 1.0;
        }
    }
}

double JsVanillaFastPaths::evalAttackerDamage(GameMap* pMap, GameAction* pAction, Unit* pAttacker,
                                              const QString& weaponId, double takenDamage,
                                              const QPoint& attackerPosition, Unit* pDefender,
                                              GameEnums::LuckDamageMode luckMode, bool fastInaccurate)
{
    const double hp = static_cast<double>(GlobalUtils::roundUp(pAttacker->getVirtualHp() - takenDamage / HP_SCALE_DIVISOR));
    if (hp <= 0.0)
    {
        return -1.0;
    }
    return evalCalcDamage(pMap, pAction, pAttacker, weaponId, attackerPosition, hp,
                          pDefender, pDefender->getPosition(), false, luckMode, fastInaccurate);
}

void JsVanillaFastPaths::evalDefenderWeaponDamage(GameMap* pMap, GameAction* pAction, Unit* pUnit,
                                                  double attackerTakenDamage, const QPoint& actionTargetField,
                                                  Unit* pDefUnit, qint32 x, qint32 y, double defenderTakenDamage,
                                                  GameEnums::LuckDamageMode luckModeDefender, double& rw, double& rh,
                                                  GameEnums::AttackRangeCheck rangeCheck, bool fastInaccurate)
{
    Q_UNUSED(attackerTakenDamage);
    double baseDamage1 = -1.0;
    double baseDamage2 = -1.0;
    const QString weaponId1 = pDefUnit->getWeapon1ID();
    if (pDefUnit->hasAmmo1() && !weaponId1.isEmpty() &&
        pDefUnit->canAttackWithWeapon(0, x, y, actionTargetField.x(), actionTargetField.y(), rangeCheck))
    {
        baseDamage1 = resolveWeaponBaseDamage(pMap, weaponId1, pUnit);
    }
    const QString weaponId2 = pDefUnit->getWeapon2ID();
    if (pDefUnit->hasAmmo2() && !weaponId2.isEmpty() &&
        pDefUnit->canAttackWithWeapon(1, x, y, actionTargetField.x(), actionTargetField.y(), rangeCheck))
    {
        baseDamage2 = resolveWeaponBaseDamage(pMap, weaponId2, pUnit);
    }
    if (baseDamage1 >= 0.0 || baseDamage2 >= 0.0)
    {
        if (baseDamage1 >= baseDamage2)
        {
            rw = evalDefenderDamage(pMap, pAction, pUnit, actionTargetField, pDefUnit, weaponId1,
                                    defenderTakenDamage, luckModeDefender, x, y, fastInaccurate);
            rh = 0.0;
        }
        else
        {
            rw = evalDefenderDamage(pMap, pAction, pUnit, actionTargetField, pDefUnit, weaponId2,
                                    defenderTakenDamage, luckModeDefender, x, y, fastInaccurate);
            rh = 1.0;
        }
    }
}

double JsVanillaFastPaths::evalDefenderDamage(GameMap* pMap, GameAction* pAction, Unit* pAttacker,
                                              const QPoint& attackerPosition, Unit* pDefender,
                                              const QString& defenderWeapon, double takenDamage,
                                              GameEnums::LuckDamageMode luckMode, qint32 defenderX, qint32 defenderY,
                                              bool fastInaccurate)
{
    const double health = pDefender->getVirtualHp() - takenDamage / HP_SCALE_DIVISOR;
    return evalCalcDamage(pMap, pAction, pDefender, defenderWeapon, QPoint(defenderX, defenderY),
                          health, pAttacker, attackerPosition, true, luckMode, fastInaccurate);
}

double JsVanillaFastPaths::evalCalcDamage(GameMap* pMap, GameAction* pAction, Unit* pAttacker,
                                          const QString& attackerWeapon, const QPoint& attackerPosition,
                                          double attackerBaseHp, Unit* pDefender, const QPoint& defenderPosition,
                                          bool isDefender, GameEnums::LuckDamageMode luckMode, bool fastInaccurate)
{
    if (attackerBaseHp <= 0.0)
    {
        return -1.0;
    }
    const double baseDamage = resolveWeaponBaseDamage(pMap, attackerWeapon, pDefender);
    double damage = baseDamage;
    if (baseDamage > 0.0)
    {
        const qreal virtualHp = pAttacker->getVirtualHpValue();
        pAttacker->setVirtualHpValue(attackerBaseHp);
        double offensive = BASE_PERCENT;
        double defensive = BASE_PERCENT;
        double attackerHp = attackerBaseHp;
        double luckDamage = 0.0;
        double positiveLuckDamage = 0.0;
        double maxPositiveLuckDamage = 0.0;
        if (!fastInaccurate)
        {
            offensive += static_cast<double>(pAttacker->getBonusOffensive(pAction, attackerPosition, pDefender, defenderPosition, isDefender, luckMode));
            defensive += static_cast<double>(pDefender->getBonusDefensive(pAction, defenderPosition, pAttacker, attackerPosition, isDefender, luckMode));
            attackerHp += static_cast<double>(pAttacker->getAttackHpBonus(attackerPosition));
            if (luckMode != GameEnums::LuckDamageMode_Off)
            {
                const qint32 luck = ACTION_FIRE_DEFAULT_LUCK + pAttacker->getBonusLuck(attackerPosition);
                const qint32 misfortune = pAttacker->getBonusMisfortune(attackerPosition);
                if (luck == -misfortune)
                {
                    luckDamage = static_cast<double>(luck);
                    positiveLuckDamage = static_cast<double>(std::max<qint32>(0, luck));
                    maxPositiveLuckDamage = positiveLuckDamage;
                }
                else if (luck > -misfortune)
                {
                    maxPositiveLuckDamage = static_cast<double>(std::max<qint32>(0, luck));
                    if (luckMode == GameEnums::LuckDamageMode_On)
                    {
                        qint32 luckValue = 0;
                        if (luck > 0)
                        {
                            luckValue = (misfortune < 0)
                                            ? GlobalUtils::randInt(-misfortune, luck)
                                            : GlobalUtils::randInt(0, luck);
                        }
                        qint32 misfortuneValue = 0;
                        if (misfortune > 0)
                        {
                            misfortuneValue = (luck < 0)
                                                  ? GlobalUtils::randInt(-misfortune, luck)
                                                  : GlobalUtils::randInt(-misfortune, 0);
                        }
                        luckDamage += static_cast<double>(luckValue + misfortuneValue);
                        positiveLuckDamage = static_cast<double>(luckValue);
                    }
                    else if (luckMode == GameEnums::LuckDamageMode_Average)
                    {
                        luckDamage += static_cast<double>(-misfortune + luck) / 2.0;
                        positiveLuckDamage = maxPositiveLuckDamage / 2.0;
                        if (misfortune < 0)
                        {
                            positiveLuckDamage = luckDamage;
                        }
                    }
                    else if (luckMode == GameEnums::LuckDamageMode_Min)
                    {
                        luckDamage -= static_cast<double>(misfortune);
                        positiveLuckDamage = static_cast<double>(std::max<qint32>(0, -misfortune));
                    }
                    else if (luckMode == GameEnums::LuckDamageMode_Max)
                    {
                        luckDamage += static_cast<double>(luck);
                        positiveLuckDamage = maxPositiveLuckDamage;
                    }
                }
            }
        }
        else
        {
            luckDamage = FAST_INACCURATE_LUCK;
        }

        damage = evalWeaponCalculateDamage(attackerWeapon, attackerHp, baseDamage, offensive, defensive, luckDamage, pAttacker->getMap());
        if (!fastInaccurate)
        {
            const qint32 attackerBaseHpInt = static_cast<qint32>(attackerBaseHp);
            Player* pAtkOwner = pAttacker->getOwner();
            bool hasTrueDamageHook = false;
            if (pAtkOwner != nullptr)
            {
                CO* pCo0 = pAtkOwner->getCO(0);
                CO* pCo1 = pAtkOwner->getCO(1);
                hasTrueDamageHook = (pCo0 != nullptr && pCo0->hasActivePerkCallback(JsCallbackId::GetTrueDamage)) ||
                                    (pCo1 != nullptr && pCo1->hasActivePerkCallback(JsCallbackId::GetTrueDamage));
            }
            if (hasTrueDamageHook)
            {
                QJSValue damageContext = m_pInterpreter->newObject();
                damageContext.setProperty(QStringLiteral("weapon"), m_pInterpreter->internString(attackerWeapon));
                damageContext.setProperty(QStringLiteral("hp"), attackerHp);
                damageContext.setProperty(QStringLiteral("baseHp"), attackerBaseHp);
                damageContext.setProperty(QStringLiteral("baseDamage"), baseDamage);
                damageContext.setProperty(QStringLiteral("offensive"), offensive);
                damageContext.setProperty(QStringLiteral("defensive"), defensive);
                damageContext.setProperty(QStringLiteral("luckDamage"), luckDamage);
                damageContext.setProperty(QStringLiteral("positiveLuckDamage"), positiveLuckDamage);
                damageContext.setProperty(QStringLiteral("maxPositiveLuckDamage"), maxPositiveLuckDamage);
                damage += static_cast<double>(pAttacker->getTrueDamage(pAction, damage, attackerPosition, attackerBaseHpInt,
                                                                       pDefender, defenderPosition, isDefender, luckMode, damageContext));
            }
            damage -= static_cast<double>(pDefender->getDamageReduction(pAction, damage, pAttacker, attackerPosition, attackerBaseHpInt,
                                                                        defenderPosition, isDefender, luckMode));
            damage -= evalPredictSupportDamageReduction(pMap, damage, pAttacker, attackerPosition, attackerBaseHp,
                                                        defenderPosition, pDefender, luckMode);
        }
        if (damage <= 0.0)
        {
            damage = 0.0;
        }
        pAttacker->setVirtualHpValue(virtualHp);
    }
    return damage;
}

double JsVanillaFastPaths::evalEnviromentDamage(GameMap* pMap, GameAction* pAction, Unit* pAttacker,
                                                const QString& attackerWeapon, const QPoint& attackerPosition,
                                                const QPoint& targetField, const QString& enviroment,
                                                GameEnums::LuckDamageMode luckMode)
{
    (void)GameMap::getMapJsThis(pMap);
    const double baseDamage = static_cast<double>(WeaponManager::getInstance()->getEnviromentDamage(attackerWeapon, enviroment));
    const double offensive = BASE_PERCENT + static_cast<double>(pAttacker->getBonusOffensive(pAction, attackerPosition, nullptr, targetField, false, luckMode));
    const double attackerHp = static_cast<double>(pAttacker->getHpRounded() + pAttacker->getAttackHpBonus(attackerPosition));
    return evalWeaponCalculateDamage(attackerWeapon, attackerHp, baseDamage, offensive, BASE_PERCENT, 0.0, pAttacker->getMap());
}

double JsVanillaFastPaths::evalWeaponCalculateDamage(const QString& weaponId, double hp, double baseDamage,
                                                     double offBonus, double defBonus, double luckDamage, GameMap* pMap)
{
    if (QJSValue func = m_pInterpreter->tryResolveSlot(weaponId, JsCallbackId::CalculateDamage);
        func.isCallable())
    {
        if (m_weaponCalculateDamage.isCallable() && func.strictlyEquals(m_weaponCalculateDamage) && pMap != nullptr)
        {
            const GameEnums::DamageFormula formula = pMap->getGameRules()->getDamageFormula();
            double calcDamage = 0.0;
            if (formula == GameEnums::DamageFormula_AdvanceWars4)
            {
                if (defBonus <= 0.0)
                {
                    offBonus += defBonus;
                    defBonus = 1.0;
                }
                if (hp <= 0.0)
                {
                    hp = 0.0;
                }
                calcDamage = (hp / HP_SCALE_DIVISOR) * baseDamage * (offBonus / defBonus) +
                             luckDamage * (hp / HP_SCALE_DIVISOR) * BASE_PERCENT / defBonus;
            }
            else
            {
                if (defBonus <= 0.0)
                {
                    offBonus += defBonus;
                    defBonus = 1.0;
                }
                if (hp < 0.0)
                {
                    hp = 0.0;
                }
                calcDamage = (hp / HP_SCALE_DIVISOR) * (baseDamage * offBonus) / BASE_PERCENT *
                                 ((AW_CLASSIC_DEFENSE_BASE - defBonus) / BASE_PERCENT) +
                             luckDamage * (hp / HP_SCALE_DIVISOR) * ((AW_CLASSIC_DEFENSE_BASE - defBonus) / BASE_PERCENT);
                if (calcDamage < 0.0 && baseDamage >= 0.0)
                {
                    calcDamage = 0.0;
                }
            }
            return calcDamage;
        }
        QJSValue erg = m_pInterpreter->invokeResolved(func, hp, baseDamage, offBonus, defBonus, luckDamage,
                                                      GameMap::getMapJsThis(pMap));
        if (erg.isNumber())
        {
            return erg.toNumber();
        }
    }
    return 0.0;
}

double JsVanillaFastPaths::evalPredictSupportDamageReduction(GameMap* pMap, double damage, Unit* pAttacker,
                                                             const QPoint& attackerPosition, double attackerBaseHp,
                                                             const QPoint& defenderPosition, Unit* pDefender,
                                                             GameEnums::LuckDamageMode luckMode)
{
    if (pMap == nullptr || pDefender == nullptr || pDefender->getOwner() == nullptr)
    {
        return 0.0;
    }
    const auto units = pMap->getEntityIndex().unitsForOwnerOrdered(pDefender->getOwner());
    std::vector<spUnit> callableUnits;
    for (Unit* pSupportUnit : units)
    {
        if (pSupportUnit != nullptr && pSupportUnit->getHp() > 0.0 &&
            pSupportUnit->getTerrain() != nullptr &&
            m_pRegistry->hasCallableSlot(pSupportUnit->m_jsObjectRef,
                                         pSupportUnit->getUnitID(),
                                         JsCallbackId::PredictSupportDamageReduction))
        {
            if (spUnit spSupport = pSupportUnit->getTerrain()->getSpUnit(); spSupport.get() == pSupportUnit)
            {
                callableUnits.push_back(std::move(spSupport));
            }
        }
    }
    for (const spUnit& pSupportUnit : callableUnits)
    {
        if (QJSValue func = m_pInterpreter->tryResolveSlot(pSupportUnit->m_jsObjectRef,
                                                           pSupportUnit->getUnitID(),
                                                           JsCallbackId::PredictSupportDamageReduction);
            func.isCallable())
        {
            (void)GameMap::getMapJsThis(pMap);
            QJSValue retInfo = m_pInterpreter->invokeResolved(func,
                                                              JsThis::getJsThis(pSupportUnit.get()),
                                                              damage,
                                                              JsThis::getJsThis(pAttacker),
                                                              m_pInterpreter->toScriptValue(attackerPosition),
                                                              attackerBaseHp,
                                                              m_pInterpreter->toScriptValue(defenderPosition),
                                                              JsThis::getJsThis(pDefender),
                                                              static_cast<qint32>(luckMode));
            if (retInfo.isArray() && retInfo.property(0).isBool() && retInfo.property(0).toBool())
            {
                const QJSValue val = retInfo.property(1);
                return val.isNumber() ? val.toNumber() : 0.0;
            }
        }
    }
    return 0.0;
}
