#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include <QJSValue>
#include <QPoint>
#include <QRectF>
#include <QString>
#include <QStringList>

#include "coreengine/jscallbackregistry.h"
#include "game/GameEnums.h"

class GameAction;
class GameMap;
class Interpreter;
class Terrain;
class Unit;

class JsVanillaFastPaths
{
public:
    enum class VanillaMovementKind : std::uint8_t
    {
        LandStandard = 0,
        Air,
        ShipAndBoat,
        SmallBoat,
        TableOnly,
        Hovercraft
    };

    static constexpr std::size_t ACTION_FIRE_SLOT_COUNT = 13;
    static constexpr std::size_t BASE_TERRAIN_DEFENSE_COUNT = 5;

    JsVanillaFastPaths();
    JsVanillaFastPaths(const JsVanillaFastPaths&) = delete;
    JsVanillaFastPaths& operator=(const JsVanillaFastPaths&) = delete;

    void attachEngine(Interpreter* pInterpreter, JsCallbackRegistry* pRegistry, const QJSValue& globalObject, std::uint64_t initialEpoch);
    void invalidate(std::uint64_t newEpoch);
    void clearForShutdown();
    void onScriptLoaded(const QString& scriptPath, bool isModScript);

    // Tier 1A pure and prototype vanilla identity fast paths
    bool isVanillaUnitUseTerrainDefense(const QJSValue& func) const;
    bool isVanillaUnitUseTerrainHide(const QJSValue& func) const;
    bool isVanillaUnitGetUnitDamage(const QJSValue& func) const;
    bool isVanillaUnitGetTypeOfWeapon1(const QJSValue& func) const;
    bool isVanillaUnitGetTypeOfWeapon2(const QJSValue& func) const;
    bool isVanillaUnitCanUseWeapon(const QJSValue& func) const;
    bool isVanillaUnitCanAttackStealthedUnit(const QJSValue& func);

    bool tryGetUnitTransportList(const QJSValue& func, JsObjectRef& unitRef, const QString& unitId, QStringList& outList);
    bool tryGetUnitActionList(const QJSValue& func, JsObjectRef& unitRef, const QString& unitId, QStringList& outList);
    bool tryGetBuildingActionList(const QJSValue& func, JsObjectRef& buildingRef, const QString& buildingId, QStringList& outList);
    bool tryIsCaptureBuilding(const QJSValue& func, const QString& buildingId, bool& outCapturable);
    bool tryIsMissileBuilding(const QJSValue& func, const QString& buildingId, bool& outMissile) const;
    bool tryGetTerrainBaseDefense(const QJSValue& func, JsObjectRef& terrainRef, const QString& terrainId, qint32& outDefense);
    bool tryGetBuildingBaseDefense(const QJSValue& func, JsObjectRef& buildingRef, const QString& buildingId, qint32& outDefense);
    bool tryGetBuildingBaseIncome(const QJSValue& func, JsObjectRef& buildingRef, const QString& buildingId, quint32& outIncome);

    // Tier 1B table-backed and composite vanilla identity fast paths
    bool tryGetWeaponBaseDamage(const QJSValue& func, const QString& weaponId, Unit* pDefender, double& outDamage);
    bool tryGetMovementPoints(const QJSValue& func, JsObjectRef* pMoveRef, const QString& movementId,
                              Terrain* pTerrain, Terrain* pCurrentTerrain, Unit* pUnit, qint32& outCost);
    bool tryGetUnitRankingMaxRang(const QJSValue& func, qint32& outMaxRang) const;
    bool tryGetUnitRankingOffensiveBonus(const QJSValue& func, qint32 rank, qint32& outBonus);
    bool tryGetUnitRankingDefensiveBonus(const QJSValue& func, qint32 rank, qint32& outBonus);

    bool isActionFireVanilla();
    QRectF evalActionFireCalcBattleDamage(GameMap* pMap, GameAction* pAction, qint32 x, qint32 y, GameEnums::LuckDamageMode luckMode);
    QRectF evalActionFireCalcBattleDamage3(GameMap* pMap, GameAction* pAction, Unit* pAttacker,
                                           qint32 atkPosX, qint32 atkPosY, Unit* pDefender, qint32 x, qint32 y,
                                           GameEnums::LuckDamageMode luckModeAtk, GameEnums::LuckDamageMode luckModeDef,
                                           bool ignoreOutOfVisionRange, bool fastInaccurate);

private:
    struct BaseTerrainDefenseSnapshot
    {
        QJSValue func;
        qint32 wasteDefense{0};
        qint32 normalDefense{0};
    };

    struct WeaponSnapshotEntry
    {
        QString weaponId;
        QString tableOwnerId;
        std::uint64_t hash{0};
        QJSValue func;
        std::uint64_t ownerHandleEpoch{0};
        std::uint32_t ownerHandle{JsObjectRef::INVALID_HANDLE};
        bool occupied{false};
    };

    struct MovementSnapshotEntry
    {
        QString movementId;
        std::uint64_t hash{0};
        VanillaMovementKind kind{VanillaMovementKind::LandStandard};
        QJSValue func;
        bool occupied{false};
    };

    struct ConstIntSnapshotEntry
    {
        QString objectId;
        std::uint64_t hash{0};
        qint32 value{0};
        QJSValue func;
        bool occupied{false};
    };

    struct ModTouchedEntry
    {
        QString key;
        std::uint64_t hash{0};
        bool occupied{false};
    };

    struct StringDoubleEntry
    {
        QString key;
        std::uint64_t hash{0};
        double value{0.0};
        bool occupied{false};
    };

    struct StringDoubleTable
    {
        std::vector<StringDoubleEntry> entries;
        std::size_t count{0};
        bool compiled{false};
        bool valid{false};
    };

    struct StringListCacheEntry
    {
        QStringList items;
        bool compiled{false};
    };

    struct RankBonusValue
    {
        double value{0.0};
        bool isNumber{false};
    };

    enum class WasteFlag : std::uint8_t
    {
        Unresolved = 0,
        NotWaste,
        IsWaste
    };

    enum class CachedIntState : std::uint8_t
    {
        Unknown = 0,
        Fallback,
        Value
    };

    struct CachedIntResult
    {
        CachedIntState state{CachedIntState::Unknown};
        qint32 value{0};
    };

    struct HandleMovementMeta
    {
        const MovementSnapshotEntry* snap{nullptr};
        bool resolved{false};
    };

    void clearEpochCaches();
    void clearVanillaSnapshots();
    bool isModTouched(const QString& key) const;
    void markModTouched(const QString& key);
    void captureHandleOnce(QJSValue& slot, const QJSValue& obj, const char* methodName);

    void insertWeaponSnapshot(const QString& weaponId, const QString& tableOwnerId, const QJSValue& func);
    WeaponSnapshotEntry* findWeaponSnapshotMutable(const QString& weaponId);
    void insertMovementSnapshot(const QString& movementId, VanillaMovementKind kind, const QJSValue& func);
    const MovementSnapshotEntry* findMovementSnapshot(const QString& movementId) const;
    void insertConstIntSnapshot(std::vector<ConstIntSnapshotEntry>& table, std::size_t& count,
                                const QString& objectId, qint32 value, const QJSValue& func);
    const ConstIntSnapshotEntry* findConstIntSnapshot(const std::vector<ConstIntSnapshotEntry>& table,
                                                      const QString& objectId) const;

    bool isVanillaWeaponGetDamageFromTable();
    bool isVanillaMovementTableGetFromTable();
    bool isTerrainBaseWaste(std::uint32_t terrainHandle);
    bool tryGetCompiledStringList(std::vector<StringListCacheEntry>& cache, std::uint32_t handle,
                                  const QString& propName, bool splitStringByComma, QStringList& outList);
    bool ensureRankingCompiled();
    bool tryGetUnitRankingBonus(const QJSValue& func, const QJSValue& expectedFunc, bool isOffensive, qint32 rank, qint32& outBonus);
    bool compilePairArrayTable(const QJSValue& arrayVal, StringDoubleTable& outTable) const;
    static bool lookupStringDouble(const StringDoubleTable& table, const QString& key, double& outValue);
    static void insertStringDoubleFirst(StringDoubleTable& table, const QString& key, double value);

    QRectF evalActionFireCalcBattleDamage4(GameMap* pMap, GameAction* pAction, Unit* pAttacker,
                                           double attackerTakenDamage, qint32 atkPosX, qint32 atkPosY,
                                           Unit* pDefender, qint32 x, qint32 y, double defenderTakenDamage,
                                           GameEnums::LuckDamageMode luckMode, GameEnums::LuckDamageMode luckModeDefender,
                                           bool ignoreOutOfVisionRange, bool fast, bool fastInaccurate);
    void evalAttackerWeaponDamage(GameMap* pMap, GameAction* pAction, Unit* pUnit, double attackerTakenDamage,
                                  const QPoint& actionTargetField, Unit* pDefUnit, qint32 x, qint32 y,
                                  double defenderTakenDamage, GameEnums::LuckDamageMode luckMode,
                                  double& rx, double& ry, GameEnums::AttackRangeCheck rangeCheck,
                                  bool fast, bool fastInaccurate);
    double evalAttackerDamage(GameMap* pMap, GameAction* pAction, Unit* pAttacker, const QString& weaponId,
                              double takenDamage, const QPoint& attackerPosition, Unit* pDefender,
                              GameEnums::LuckDamageMode luckMode, bool fastInaccurate);
    void evalDefenderWeaponDamage(GameMap* pMap, GameAction* pAction, Unit* pUnit, double attackerTakenDamage,
                                  const QPoint& actionTargetField, Unit* pDefUnit, qint32 x, qint32 y,
                                  double defenderTakenDamage, GameEnums::LuckDamageMode luckModeDefender,
                                  double& rw, double& rh, GameEnums::AttackRangeCheck rangeCheck, bool fastInaccurate);
    double evalDefenderDamage(GameMap* pMap, GameAction* pAction, Unit* pAttacker, const QPoint& attackerPosition,
                              Unit* pDefender, const QString& defenderWeapon, double takenDamage,
                              GameEnums::LuckDamageMode luckMode, qint32 defenderX, qint32 defenderY, bool fastInaccurate);
    double evalCalcDamage(GameMap* pMap, GameAction* pAction, Unit* pAttacker, const QString& attackerWeapon,
                          const QPoint& attackerPosition, double attackerBaseHp, Unit* pDefender,
                          const QPoint& defenderPosition, bool isDefender,
                          GameEnums::LuckDamageMode luckMode, bool fastInaccurate);
    double evalEnviromentDamage(GameMap* pMap, GameAction* pAction, Unit* pAttacker, const QString& attackerWeapon,
                                const QPoint& attackerPosition, const QPoint& targetField,
                                const QString& enviroment, GameEnums::LuckDamageMode luckMode);
    double evalWeaponCalculateDamage(const QString& weaponId, double hp, double baseDamage,
                                     double offBonus, double defBonus, double luckDamage, GameMap* pMap);
    double resolveWeaponBaseDamage(GameMap* pMap, const QString& weaponId, Unit* pTarget);
    double evalPredictSupportDamageReduction(GameMap* pMap, double damage, Unit* pAttacker,
                                             const QPoint& attackerPosition, double attackerBaseHp,
                                             const QPoint& defenderPosition, Unit* pDefender,
                                             GameEnums::LuckDamageMode luckMode);

private:
    Interpreter* m_pInterpreter{nullptr};
    JsCallbackRegistry* m_pRegistry{nullptr};
    QJSValue m_globalObject;
    std::uint64_t m_cacheEpoch{0};

    // Immutable vanilla function snapshots (captured once from !isModPath scripts)
    QJSValue m_unitUseTerrainDefense;
    QJSValue m_unitUseTerrainHide;
    QJSValue m_unitGetUnitDamage;
    QJSValue m_unitGetTypeOfWeapon1;
    QJSValue m_unitGetTypeOfWeapon2;
    QJSValue m_unitCanUseWeapon;
    QJSValue m_unitCanAttackStealthedUnit;
    QJSValue m_unitTypeToGround;
    QJSValue m_unitGetTransportUnits;
    QJSValue m_unitGetActions;
    QJSValue m_buildingGetDefense;
    QJSValue m_buildingGetBaseIncome;
    QJSValue m_buildingGetActions;
    QJSValue m_weaponGetDamageFromTable;
    QJSValue m_weaponCalculateDamage;
    QJSValue m_movementTableGetFromTable;
    QJSValue m_rankingGetMaxRang;
    QJSValue m_rankingGetOffensiveBonus;
    QJSValue m_rankingGetDefensiveBonus;
    QJSValue m_actionCaptureGetCapturableBuildings;
    QJSValue m_actionMissileGetMissileBuildings;
    std::array<QJSValue, ACTION_FIRE_SLOT_COUNT> m_actionFireHandles;
    std::array<BaseTerrainDefenseSnapshot, BASE_TERRAIN_DEFENSE_COUNT> m_baseTerrainDefense;

    std::vector<WeaponSnapshotEntry> m_vanillaWeapons;
    std::size_t m_vanillaWeaponCount{0};
    std::vector<MovementSnapshotEntry> m_vanillaMovements;
    std::size_t m_vanillaMovementCount{0};
    std::vector<ConstIntSnapshotEntry> m_vanillaConstDefenses;
    std::size_t m_vanillaConstDefenseCount{0};
    std::vector<ConstIntSnapshotEntry> m_vanillaConstIncomes;
    std::size_t m_vanillaConstIncomeCount{0};
    std::vector<ModTouchedEntry> m_modTouched;
    std::size_t m_modTouchedCount{0};

    // Epoch-compiled live JS tables (invalidated on every script epoch bump)
    bool m_unitTypeToGroundChecked{false};
    bool m_unitTypeToGroundVanilla{false};
    bool m_weaponGetDamageFromTableChecked{false};
    bool m_weaponGetDamageFromTableVanilla{false};
    bool m_movementGetFromTableChecked{false};
    bool m_movementGetFromTableVanilla{false};
    bool m_actionFireChecked{false};
    bool m_actionFireVanilla{false};
    bool m_capturableBuildingsCompiled{false};
    bool m_capturableBuildingsValid{false};
    QStringList m_capturableBuildings;
    bool m_rankingCompiled{false};
    bool m_rankingOffensiveValid{false};
    bool m_rankingDefensiveValid{false};
    std::vector<RankBonusValue> m_rankingOffensiveBonus;
    std::vector<RankBonusValue> m_rankingDefensiveBonus;

    std::vector<StringDoubleTable> m_damageTables;
    std::vector<StringDoubleTable> m_movementTables;
    std::vector<HandleMovementMeta> m_movementMetaByHandle;
    std::vector<StringListCacheEntry> m_actionLists;
    std::vector<StringListCacheEntry> m_transportLists;
    std::vector<WasteFlag> m_terrainIsWaste;
    std::vector<CachedIntResult> m_terrainDefenseByHandle;
    std::vector<CachedIntResult> m_buildingDefenseByHandle;
    std::vector<CachedIntResult> m_buildingIncomeByHandle;
};
