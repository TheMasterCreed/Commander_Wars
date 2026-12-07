#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

#include <QJSValue>
#include <QString>

class QJSEngine;

enum class JsCallbackId : std::uint8_t
{
    // Combat Offense/Defense/Damage/Luck/Counter (22)
    GetOffensiveBonus = 0,
    GetDefensiveBonus,
    GetDeffensiveBonus,
    GetOffensiveReduction,
    GetDeffensiveReduction,
    GetBonusOffensive,
    GetBonusDefensive,
    GetOffensiveFieldBonus,
    GetDeffensiveFieldBonus,
    GetAttackHpBonus,
    GetDamageReduction,
    GetTrueDamage,
    GetBonusLuck,
    GetEnemyBonusLuck,
    GetBonusMisfortune,
    GetEnemyBonusMisfortune,
    GetFirstStrike,
    CanCounterAttack,
    CanCounterOnRangeAttacks,
    CanAttackStealthedUnit,
    GetBaseDamage,
    CalcBattleDamage3,

    // Terrain Defense, Weather & Vision (17)
    GetDefense,
    UseTerrainDefense,
    GetTerrainDefenseModifier,
    GetEnemyTerrainDefenseModifier,
    GetWeatherImmune,
    GetOffensiveModifier,
    GetDefensiveModifier,
    GetVision,
    GetVisionBonus,
    GetBonusVision,
    GetVisionHide,
    UseTerrainHide,
    GetVisionrangeModifier,
    GetEnemyVisionBonus,
    GetPerfectVision,
    GetHpHidden,
    GetPerfectHpView,

    // Movement, Range, Economy & Power (17)
    GetMovementpoints,
    GetMovementcostModifier,
    GetMovementCostModifier,
    GetMovementpointModifier,
    GetOtherMovementpointModifier,
    GetMovementFuelCostModifier,
    GetFirerangeModifier,
    GetEnemyFirerangeModifier,
    GetMinFirerangeModifier,
    CanMoveAndFire,
    GetCanMoveAndFire,
    GetCaptureBonus,
    GetBaseCost,
    GetCostReduction,
    GetCostModifier,
    GetEnemyCostModifier,
    GetPowerChargeBonus,

    // Section 7.1 Hot Sites (17)
    GetEnviromentDamage,
    GetSupportsFastPfs,
    CalcBattleDamage,
    ExtendedCanAttackCheck,
    GetCapturableBuildings,
    GetMissileBuildings,
    GetTypeOfWeapon1,
    GetTypeOfWeapon2,
    GetTransportUnits,
    GetUnitDamageID,
    GetUnitDamage,
    GetActions,
    CanUseWeapon,
    GetMaxRang,
    GetIcon,
    GetName,
    UnloadIcons,
    GetBaseIncome,
    CalculateDamage,
    PredictSupportDamageReduction,

    Count
};

enum class CallbackLookupState : std::uint8_t
{
    Missing = 0,
    Callable
};

struct CallbackBitMask
{
    static constexpr std::size_t WORD_COUNT = 2;
    static constexpr std::size_t BITS_PER_WORD = 64;
    static constexpr std::size_t BIT_CAPACITY = WORD_COUNT * BITS_PER_WORD;

    std::array<std::uint64_t, WORD_COUNT> words{0, 0};

    void clear();
    bool test(JsCallbackId id) const;
    void set(JsCallbackId id);
    void mergeFrom(const CallbackBitMask& other);
};

class JsCallbackRegistry;

class JsObjectRef
{
public:
    static constexpr std::uint32_t INVALID_HANDLE = std::numeric_limits<std::uint32_t>::max();

    JsObjectRef() = default;

    std::uint32_t resolve(JsCallbackRegistry& registry, const QString& objectId);
    void reset();
    std::uint32_t handle() const;
    std::uint64_t epoch() const;

private:
    std::uint32_t m_handle{INVALID_HANDLE};
    std::uint64_t m_epoch{0};
};

struct FallbackLookupResult
{
    CallbackLookupState state{CallbackLookupState::Missing};
    QJSValue handle;
};

class JsCallbackRegistry
{
public:
    static constexpr std::size_t CALLBACK_SLOT_COUNT = static_cast<std::size_t>(JsCallbackId::Count);

    JsCallbackRegistry();
    JsCallbackRegistry(const JsCallbackRegistry&) = delete;
    JsCallbackRegistry& operator=(const JsCallbackRegistry&) = delete;

    void attachEngine(QJSEngine* pEngine, const QJSValue& globalObject, std::uint64_t initialEpoch);
    void invalidate(std::uint64_t newEpoch);
    void clearForShutdown();

    std::uint64_t epoch() const;
    std::uint32_t resolveObjectHandle(const QString& objectId);
    QJSValue resolveObjectHandleValue(std::uint32_t handle);

    QJSValue tryResolveSlot(JsObjectRef& ref, const QString& objectId, JsCallbackId id);
    QJSValue tryResolveSlot(const QString& objectId, JsCallbackId id);
    QJSValue tryResolveSlotByHandle(std::uint32_t handle, JsCallbackId id);

    bool hasCallableSlot(JsObjectRef& ref, const QString& objectId, JsCallbackId id);
    bool hasCallableSlot(const QString& objectId, JsCallbackId id);
    CallbackBitMask resolveCallbackMask(const QString& objectId, std::span<const JsCallbackId> callbackSlots);
    bool anyTerrainHasCallback(JsCallbackId id);

    FallbackLookupResult lookupFallback(const QString& obj, const QString& func);
    static const char* methodName(JsCallbackId id);
    static std::span<const JsCallbackId> coCallbackSlots();
    static std::uint64_t hashString(const QString& text);

private:
    struct ObjectNameEntry
    {
        QString key;
        std::uint64_t hash{0};
        std::uint32_t handle{JsObjectRef::INVALID_HANDLE};
        bool occupied{false};
    };

    struct ObjectSlotCache
    {
        QString objectId;
        QJSValue objectHandle;
        bool objectResolved{false};
        CallbackBitMask resolvedMask;
        CallbackBitMask callableMask;
        std::array<QJSValue, CALLBACK_SLOT_COUNT> handles;
    };

    struct FallbackEntry
    {
        QString obj;
        QString func;
        std::uint64_t hash{0};
        CallbackLookupState state{CallbackLookupState::Missing};
        QJSValue handle;
        bool occupied{false};
    };

    QJSValue ensureSlotResolved(std::uint32_t handle, JsCallbackId id);
    bool hasCallableSlotByHandle(std::uint32_t handle, JsCallbackId id);
    void rehashObjectNames(std::size_t newCapacity);
    void rehashFallback(std::size_t newCapacity);
    static std::uint64_t hashPair(const QString& lhs, const QString& rhs);

private:
    QJSEngine* m_pEngine{nullptr};
    QJSValue m_globalObject;
    std::uint64_t m_cacheEpoch{1};
    std::array<QString, CALLBACK_SLOT_COUNT> m_slotNames;
    std::vector<ObjectNameEntry> m_objectNameTable;
    std::size_t m_objectNameCount{0};
    std::vector<ObjectSlotCache> m_objects;
    std::vector<FallbackEntry> m_fallbackTable;
    std::size_t m_fallbackCount{0};
    CallbackBitMask m_anyTerrainResolvedMask;
    CallbackBitMask m_anyTerrainCallbackMask;
};
