#include "coreengine/jscallbackregistry.h"

#include <QHashFunctions>
#include <QJSEngine>

#include "resource_management/terrainmanager.h"

namespace
{
    constexpr std::size_t INITIAL_OBJECT_TABLE_CAPACITY = 256;
    constexpr std::size_t INITIAL_FALLBACK_TABLE_CAPACITY = 512;
    constexpr std::size_t LOAD_FACTOR_NUMERATOR = 65;
    constexpr std::size_t LOAD_FACTOR_DENOMINATOR = 100;
    constexpr std::uint64_t HASH_COMBINE_MULT = 0x9E3779B97F4A7C15ULL;
    constexpr unsigned int HASH_SHIFT_LEFT = 6U;
    constexpr unsigned int HASH_SHIFT_RIGHT = 2U;

    constexpr std::array<const char*, JsCallbackRegistry::CALLBACK_SLOT_COUNT> CALLBACK_METHOD_NAMES = {
        // Combat Offense/Defense/Damage/Luck/Counter (22)
        "getOffensiveBonus",
        "getDefensiveBonus",
        "getDeffensiveBonus",
        "getOffensiveReduction",
        "getDeffensiveReduction",
        "getBonusOffensive",
        "getBonusDefensive",
        "getOffensiveFieldBonus",
        "getDeffensiveFieldBonus",
        "getAttackHpBonus",
        "getDamageReduction",
        "getTrueDamage",
        "getBonusLuck",
        "getEnemyBonusLuck",
        "getBonusMisfortune",
        "getEnemyBonusMisfortune",
        "getFirstStrike",
        "canCounterAttack",
        "canCounterOnRangeAttacks",
        "canAttackStealthedUnit",
        "getBaseDamage",
        "calcBattleDamage3",

        // Terrain Defense, Weather & Vision (17)
        "getDefense",
        "useTerrainDefense",
        "getTerrainDefenseModifier",
        "getEnemyTerrainDefenseModifier",
        "getWeatherImmune",
        "getOffensiveModifier",
        "getDefensiveModifier",
        "getVision",
        "getVisionBonus",
        "getBonusVision",
        "getVisionHide",
        "useTerrainHide",
        "getVisionrangeModifier",
        "getEnemyVisionBonus",
        "getPerfectVision",
        "getHpHidden",
        "getPerfectHpView",

        // Movement, Range, Economy & Power (17)
        "getMovementpoints",
        "getMovementcostModifier",
        "getMovementCostModifier",
        "getMovementpointModifier",
        "getOtherMovementpointModifier",
        "getMovementFuelCostModifier",
        "getFirerangeModifier",
        "getEnemyFirerangeModifier",
        "getMinFirerangeModifier",
        "canMoveAndFire",
        "getCanMoveAndFire",
        "getCaptureBonus",
        "getBaseCost",
        "getCostReduction",
        "getCostModifier",
        "getEnemyCostModifier",
        "getPowerChargeBonus",

        // Section 7.1 Hot Sites (17)
        "getEnviromentDamage",
        "getSupportsFastPfs",
        "calcBattleDamage",
        "extendedCanAttackCheck",
        "getCapturableBuildings",
        "getMissileBuildings",
        "getTypeOfWeapon1",
        "getTypeOfWeapon2",
        "getTransportUnits",
        "getUnitDamageID",
        "getUnitDamage",
        "getActions",
        "canUseWeapon",
        "getMaxRang",
        "getIcon",
        "getName",
        "unloadIcons",
        "getBaseIncome",
        "calculateDamage",
        "predictSupportDamageReduction"
    };

    constexpr bool stringsEqualConstexpr(const char* a, const char* b)
    {
        while (*a != '\0' && *b != '\0')
        {
            if (*a != *b)
            {
                return false;
            }
            ++a;
            ++b;
        }
        return *a == *b;
    }

    constexpr bool hasUniqueCallbackNames()
    {
        for (std::size_t i = 0; i < CALLBACK_METHOD_NAMES.size(); ++i)
        {
            if (CALLBACK_METHOD_NAMES[i] == nullptr || CALLBACK_METHOD_NAMES[i][0] == '\0')
            {
                return false;
            }
            for (std::size_t j = i + 1; j < CALLBACK_METHOD_NAMES.size(); ++j)
            {
                if (stringsEqualConstexpr(CALLBACK_METHOD_NAMES[i], CALLBACK_METHOD_NAMES[j]))
                {
                    return false;
                }
            }
        }
        return true;
    }

    static_assert(JsCallbackRegistry::CALLBACK_SLOT_COUNT <= CallbackBitMask::BIT_CAPACITY,
                  "JsCallbackId exceeds 128-bit CallbackBitMask capacity");
    static_assert(CALLBACK_METHOD_NAMES.size() == JsCallbackRegistry::CALLBACK_SLOT_COUNT,
                  "CALLBACK_METHOD_NAMES size mismatch with JsCallbackId::Count");
    static_assert(hasUniqueCallbackNames(),
                  "Duplicate or empty method name in CALLBACK_METHOD_NAMES");

    constexpr std::array<JsCallbackId, 34> CO_CALLBACK_SLOT_LIST = {
        JsCallbackId::GetOffensiveBonus,
        JsCallbackId::GetDeffensiveBonus,
        JsCallbackId::GetOffensiveReduction,
        JsCallbackId::GetDeffensiveReduction,
        JsCallbackId::GetAttackHpBonus,
        JsCallbackId::GetDamageReduction,
        JsCallbackId::GetTrueDamage,
        JsCallbackId::GetBonusLuck,
        JsCallbackId::GetEnemyBonusLuck,
        JsCallbackId::GetBonusMisfortune,
        JsCallbackId::GetEnemyBonusMisfortune,
        JsCallbackId::GetFirstStrike,
        JsCallbackId::CanCounterAttack,
        JsCallbackId::GetTerrainDefenseModifier,
        JsCallbackId::GetEnemyTerrainDefenseModifier,
        JsCallbackId::GetWeatherImmune,
        JsCallbackId::GetVisionrangeModifier,
        JsCallbackId::GetEnemyVisionBonus,
        JsCallbackId::GetPerfectVision,
        JsCallbackId::GetHpHidden,
        JsCallbackId::GetPerfectHpView,
        JsCallbackId::GetMovementcostModifier,
        JsCallbackId::GetMovementpointModifier,
        JsCallbackId::GetOtherMovementpointModifier,
        JsCallbackId::GetMovementFuelCostModifier,
        JsCallbackId::GetFirerangeModifier,
        JsCallbackId::GetEnemyFirerangeModifier,
        JsCallbackId::GetMinFirerangeModifier,
        JsCallbackId::GetCanMoveAndFire,
        JsCallbackId::GetCaptureBonus,
        JsCallbackId::GetCostModifier,
        JsCallbackId::GetEnemyCostModifier,
        JsCallbackId::GetPowerChargeBonus,
        JsCallbackId::GetTransportUnits
    };

    bool isDynamicMapGlobal(const QString& obj)
    {
        return obj == QLatin1String("map");
    }
}

void CallbackBitMask::clear()
{
    words[0] = 0;
    words[1] = 0;
}

bool CallbackBitMask::test(JsCallbackId id) const
{
    const std::size_t idx = static_cast<std::size_t>(id);
    return (words[idx / BITS_PER_WORD] & (1ULL << (idx % BITS_PER_WORD))) != 0;
}

void CallbackBitMask::set(JsCallbackId id)
{
    const std::size_t idx = static_cast<std::size_t>(id);
    words[idx / BITS_PER_WORD] |= (1ULL << (idx % BITS_PER_WORD));
}

void CallbackBitMask::mergeFrom(const CallbackBitMask& other)
{
    words[0] |= other.words[0];
    words[1] |= other.words[1];
}

std::uint32_t JsObjectRef::resolve(JsCallbackRegistry& registry, const QString& objectId)
{
    const std::uint64_t currentEpoch = registry.epoch();
    if (m_epoch == currentEpoch && m_handle != INVALID_HANDLE)
    {
        return m_handle;
    }
    m_handle = registry.resolveObjectHandle(objectId);
    m_epoch = currentEpoch;
    return m_handle;
}

void JsObjectRef::reset()
{
    m_handle = INVALID_HANDLE;
    m_epoch = 0;
}

std::uint32_t JsObjectRef::handle() const
{
    return m_handle;
}

std::uint64_t JsObjectRef::epoch() const
{
    return m_epoch;
}

JsCallbackRegistry::JsCallbackRegistry()
{
    for (std::size_t i = 0; i < CALLBACK_SLOT_COUNT; ++i)
    {
        m_slotNames[i] = QString::fromLatin1(CALLBACK_METHOD_NAMES[i]);
    }
}

void JsCallbackRegistry::attachEngine(QJSEngine* pEngine, const QJSValue& globalObject, std::uint64_t initialEpoch)
{
    m_pEngine = pEngine;
    m_globalObject = globalObject;
    invalidate(initialEpoch);
}

void JsCallbackRegistry::invalidate(std::uint64_t newEpoch)
{
    m_objects.clear();
    m_objectNameTable.clear();
    m_objectNameCount = 0;
    m_fallbackTable.clear();
    m_fallbackCount = 0;
    m_anyTerrainResolvedMask.clear();
    m_anyTerrainCallbackMask.clear();
    m_cacheEpoch = newEpoch;
}

void JsCallbackRegistry::clearForShutdown()
{
    m_objects.clear();
    m_objectNameTable.clear();
    m_objectNameCount = 0;
    m_fallbackTable.clear();
    m_fallbackCount = 0;
    m_anyTerrainResolvedMask.clear();
    m_anyTerrainCallbackMask.clear();
    m_globalObject = QJSValue();
    m_pEngine = nullptr;
}

std::uint64_t JsCallbackRegistry::epoch() const
{
    return m_cacheEpoch;
}

std::uint32_t JsCallbackRegistry::resolveObjectHandle(const QString& objectId)
{
    if (objectId.isEmpty() || isDynamicMapGlobal(objectId))
    {
        return JsObjectRef::INVALID_HANDLE;
    }
    if (m_objectNameTable.empty())
    {
        m_objectNameTable.resize(INITIAL_OBJECT_TABLE_CAPACITY);
    }
    else if ((m_objectNameCount + 1) * LOAD_FACTOR_DENOMINATOR >= m_objectNameTable.size() * LOAD_FACTOR_NUMERATOR)
    {
        rehashObjectNames(m_objectNameTable.size() * 2);
    }
    const std::uint64_t hash = hashString(objectId);
    const std::size_t mask = m_objectNameTable.size() - 1;
    std::size_t slot = static_cast<std::size_t>(hash) & mask;
    while (m_objectNameTable[slot].occupied)
    {
        if (m_objectNameTable[slot].hash == hash && m_objectNameTable[slot].key == objectId)
        {
            return m_objectNameTable[slot].handle;
        }
        slot = (slot + 1) & mask;
    }
    const std::uint32_t newHandle = static_cast<std::uint32_t>(m_objects.size());
    ObjectSlotCache cache;
    cache.objectId = objectId;
    m_objects.push_back(std::move(cache));
    m_objectNameTable[slot] = ObjectNameEntry{objectId, hash, newHandle, true};
    ++m_objectNameCount;
    return newHandle;
}

QJSValue JsCallbackRegistry::tryResolveSlot(JsObjectRef& ref, const QString& objectId, JsCallbackId id)
{
    if (m_pEngine == nullptr || objectId.isEmpty())
    {
        return QJSValue();
    }
    if (isDynamicMapGlobal(objectId))
    {
        QJSValue prop = m_globalObject.property(objectId).property(m_slotNames[static_cast<std::size_t>(id)]);
        return prop.isCallable() ? prop : QJSValue();
    }
    const std::uint32_t handle = ref.resolve(*this, objectId);
    return tryResolveSlotByHandle(handle, id);
}

QJSValue JsCallbackRegistry::tryResolveSlot(const QString& objectId, JsCallbackId id)
{
    if (m_pEngine == nullptr || objectId.isEmpty())
    {
        return QJSValue();
    }
    if (isDynamicMapGlobal(objectId))
    {
        QJSValue prop = m_globalObject.property(objectId).property(m_slotNames[static_cast<std::size_t>(id)]);
        return prop.isCallable() ? prop : QJSValue();
    }
    const std::uint32_t handle = resolveObjectHandle(objectId);
    return tryResolveSlotByHandle(handle, id);
}

QJSValue JsCallbackRegistry::tryResolveSlotByHandle(std::uint32_t handle, JsCallbackId id)
{
    if (handle >= m_objects.size())
    {
        return QJSValue();
    }
    if (m_objects[handle].resolvedMask.test(id))
    {
        if (!m_objects[handle].callableMask.test(id))
        {
            return QJSValue();
        }
        // Copy by value onto caller stack so re-entrant invalidate() or vector growth cannot UAF.
        return m_objects[handle].handles[static_cast<std::size_t>(id)];
    }
    return ensureSlotResolved(handle, id);
}

bool JsCallbackRegistry::hasCallableSlotByHandle(std::uint32_t handle, JsCallbackId id)
{
    if (handle >= m_objects.size())
    {
        return false;
    }
    if (!m_objects[handle].resolvedMask.test(id))
    {
        return ensureSlotResolved(handle, id).isCallable();
    }
    return m_objects[handle].callableMask.test(id);
}

bool JsCallbackRegistry::hasCallableSlot(JsObjectRef& ref, const QString& objectId, JsCallbackId id)
{
    if (m_pEngine == nullptr || objectId.isEmpty())
    {
        return false;
    }
    if (isDynamicMapGlobal(objectId))
    {
        return m_globalObject.property(objectId).property(m_slotNames[static_cast<std::size_t>(id)]).isCallable();
    }
    return hasCallableSlotByHandle(ref.resolve(*this, objectId), id);
}

bool JsCallbackRegistry::hasCallableSlot(const QString& objectId, JsCallbackId id)
{
    if (m_pEngine == nullptr || objectId.isEmpty())
    {
        return false;
    }
    if (isDynamicMapGlobal(objectId))
    {
        return m_globalObject.property(objectId).property(m_slotNames[static_cast<std::size_t>(id)]).isCallable();
    }
    return hasCallableSlotByHandle(resolveObjectHandle(objectId), id);
}

CallbackBitMask JsCallbackRegistry::resolveCallbackMask(const QString& objectId, std::span<const JsCallbackId> callbackSlots)
{
    CallbackBitMask result;
    if (m_pEngine == nullptr || objectId.isEmpty() || isDynamicMapGlobal(objectId))
    {
        return result;
    }
    const std::uint64_t startEpoch = m_cacheEpoch;
    const std::uint32_t handle = resolveObjectHandle(objectId);
    if (handle >= m_objects.size())
    {
        return result;
    }
    for (JsCallbackId id : callbackSlots)
    {
        if (m_cacheEpoch == startEpoch && handle < m_objects.size())
        {
            if (hasCallableSlotByHandle(handle, id))
            {
                result.set(id);
            }
        }
        else if (hasCallableSlot(objectId, id))
        {
            result.set(id);
        }
    }
    return result;
}

bool JsCallbackRegistry::anyTerrainHasCallback(JsCallbackId id)
{
    if (m_pEngine == nullptr)
    {
        return false;
    }
    if (m_anyTerrainResolvedMask.test(id))
    {
        return m_anyTerrainCallbackMask.test(id);
    }
    bool found = false;
    TerrainManager* pTerrainManager = TerrainManager::getInstance();
    if (pTerrainManager != nullptr)
    {
        const QStringList& terrains = pTerrainManager->getLoadedRessources();
        for (const QString& terrainId : terrains)
        {
            if (hasCallableSlot(terrainId, id))
            {
                found = true;
                break;
            }
        }
    }
    m_anyTerrainResolvedMask.set(id);
    if (found)
    {
        m_anyTerrainCallbackMask.set(id);
    }
    return found;
}

FallbackLookupResult JsCallbackRegistry::lookupFallback(const QString& obj, const QString& func)
{
    FallbackLookupResult result;
    if (m_pEngine == nullptr || obj.isEmpty() || func.isEmpty())
    {
        return result;
    }
    // Dynamic "map" global is rebound per GameMap call and must never be cached.
    if (isDynamicMapGlobal(obj))
    {
        QJSValue objectVal = m_globalObject.property(obj);
        if (objectVal.isObject())
        {
            QJSValue fnVal = objectVal.property(func);
            if (fnVal.isCallable())
            {
                result.state = CallbackLookupState::Callable;
                result.handle = fnVal;
            }
        }
        return result;
    }
    if (m_fallbackTable.empty())
    {
        m_fallbackTable.resize(INITIAL_FALLBACK_TABLE_CAPACITY);
    }
    else if ((m_fallbackCount + 1) * LOAD_FACTOR_DENOMINATOR >= m_fallbackTable.size() * LOAD_FACTOR_NUMERATOR)
    {
        rehashFallback(m_fallbackTable.size() * 2);
    }
    const std::uint64_t hash = hashPair(obj, func);
    const std::size_t mask = m_fallbackTable.size() - 1;
    std::size_t slot = static_cast<std::size_t>(hash) & mask;
    while (m_fallbackTable[slot].occupied)
    {
        if (m_fallbackTable[slot].hash == hash &&
            m_fallbackTable[slot].obj == obj &&
            m_fallbackTable[slot].func == func)
        {
            result.state = m_fallbackTable[slot].state;
            if (result.state == CallbackLookupState::Callable)
            {
                result.handle = m_fallbackTable[slot].handle;
            }
            return result;
        }
        slot = (slot + 1) & mask;
    }
    QJSValue objectVal = m_globalObject.property(obj);
    QJSValue fnVal;
    CallbackLookupState state = CallbackLookupState::Missing;
    if (objectVal.isObject())
    {
        fnVal = objectVal.property(func);
        if (fnVal.isCallable())
        {
            state = CallbackLookupState::Callable;
        }
        else
        {
            fnVal = QJSValue();
        }
    }
    m_fallbackTable[slot] = FallbackEntry{obj, func, hash, state, fnVal, true};
    ++m_fallbackCount;
    result.state = state;
    result.handle = fnVal;
    return result;
}

const char* JsCallbackRegistry::methodName(JsCallbackId id)
{
    const std::size_t idx = static_cast<std::size_t>(id);
    if (idx < CALLBACK_SLOT_COUNT)
    {
        return CALLBACK_METHOD_NAMES[idx];
    }
    return "";
}

std::span<const JsCallbackId> JsCallbackRegistry::coCallbackSlots()
{
    return CO_CALLBACK_SLOT_LIST;
}

QJSValue JsCallbackRegistry::resolveObjectHandleValue(std::uint32_t handle)
{
    if (handle >= m_objects.size())
    {
        return QJSValue();
    }
    if (m_objects[handle].objectResolved)
    {
        return m_objects[handle].objectHandle;
    }
    const std::uint64_t startEpoch = m_cacheEpoch;
    const QString objectId = m_objects[handle].objectId;
    QJSValue objectVal = m_globalObject.property(objectId);
    if (m_cacheEpoch == startEpoch && handle < m_objects.size())
    {
        m_objects[handle].objectHandle = objectVal;
        m_objects[handle].objectResolved = true;
    }
    return objectVal;
}

QJSValue JsCallbackRegistry::ensureSlotResolved(std::uint32_t handle, JsCallbackId id)
{
    const std::uint64_t startEpoch = m_cacheEpoch;
    QJSValue objectVal = resolveObjectHandleValue(handle);
    QJSValue resolvedFunc;
    if (objectVal.isObject())
    {
        const std::size_t slot = static_cast<std::size_t>(id);
        QJSValue prop = objectVal.property(m_slotNames[slot]);
        if (prop.isCallable())
        {
            resolvedFunc = prop;
        }
    }
    if (m_cacheEpoch == startEpoch && handle < m_objects.size())
    {
        ObjectSlotCache& cache = m_objects[handle];
        if (resolvedFunc.isCallable())
        {
            cache.handles[static_cast<std::size_t>(id)] = resolvedFunc;
            cache.callableMask.set(id);
        }
        cache.resolvedMask.set(id);
    }
    return resolvedFunc;
}

void JsCallbackRegistry::rehashObjectNames(std::size_t newCapacity)
{
    std::vector<ObjectNameEntry> next(newCapacity);
    const std::size_t mask = newCapacity - 1;
    for (ObjectNameEntry& entry : m_objectNameTable)
    {
        if (entry.occupied)
        {
            std::size_t slot = static_cast<std::size_t>(entry.hash) & mask;
            while (next[slot].occupied)
            {
                slot = (slot + 1) & mask;
            }
            next[slot] = std::move(entry);
        }
    }
    m_objectNameTable = std::move(next);
}

void JsCallbackRegistry::rehashFallback(std::size_t newCapacity)
{
    std::vector<FallbackEntry> next(newCapacity);
    const std::size_t mask = newCapacity - 1;
    for (FallbackEntry& entry : m_fallbackTable)
    {
        if (entry.occupied)
        {
            std::size_t slot = static_cast<std::size_t>(entry.hash) & mask;
            while (next[slot].occupied)
            {
                slot = (slot + 1) & mask;
            }
            next[slot] = std::move(entry);
        }
    }
    m_fallbackTable = std::move(next);
}

std::uint64_t JsCallbackRegistry::hashString(const QString& text)
{
    return static_cast<std::uint64_t>(qHash(text));
}

std::uint64_t JsCallbackRegistry::hashPair(const QString& lhs, const QString& rhs)
{
    const std::uint64_t h1 = hashString(lhs);
    const std::uint64_t h2 = hashString(rhs);
    return h1 ^ (h2 + HASH_COMBINE_MULT + (h1 << HASH_SHIFT_LEFT) + (h1 >> HASH_SHIFT_RIGHT));
}
