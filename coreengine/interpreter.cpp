#include "coreengine/interpreter.h"
#include "coreengine/globalutils.h"
#include "coreengine/scriptfunctionsource.h"
#include "coreengine/audiomanager.h"
#include "coreengine/userdata.h"
#include "coreengine/gameconsole.h"
#include "coreengine/virtualpaths.h"

#ifdef COW_COUNTERPOINT_TESTING
#include "tests/counterpoint_ai/counterpointtestsupport.h"
#endif

#ifdef COW_AI_ARENA_TESTING
#include "tests/arena/arenatestsupport.h"
#endif

#include "resource_management/fontmanager.h"
#include "resource_management/cospritemanager.h"
#include "resource_management/terrainmanager.h"
#include "resource_management/buildingspritemanager.h"
#include "resource_management/coperkmanager.h"
#include "resource_management/unitspritemanager.h"
#include "resource_management/gamerulemanager.h"

#include <QDir>
#include <QHashFunctions>
#include <QJSManagedValue>
#include <QTextStream>
#include <QThread>

#include "game/gamemap.h"

namespace
{
    constexpr std::size_t INITIAL_INTERNED_STRING_CAPACITY = 512;
    constexpr std::size_t MAX_INTERNED_STRINGS = 4096;
    constexpr std::size_t INTERNED_LOAD_NUMERATOR = 65;
    constexpr std::size_t INTERNED_LOAD_DENOMINATOR = 100;
}
std::atomic<std::uint64_t> Interpreter::s_scriptEpoch{1};
spInterpreter Interpreter::m_pInstance{nullptr};
QString Interpreter::m_runtimeData;

Interpreter* Interpreter::createInstance(QObject* pParent)
{
    if (m_pInstance.get() == nullptr)
    {
        m_pInstance = MemoryManagement::create<Interpreter>(pParent);
        m_pInstance->init();
    }
    else
    {
        oxygine::handleErrorPolicy(oxygine::ep_show_error, "illegal interpreter creation");
    }
    return m_pInstance.get();
}

Interpreter::Interpreter(QObject* pParent)
    : QJSEngine(pParent)
{
#ifdef GRAPHICSUPPORT
    setObjectName("Interpreter");
#endif
    setCppOwnerShip(this);
    connect(this, &Interpreter::sigNetworkGameFinished, this, &Interpreter::networkGameFinished, Qt::QueuedConnection);
    installExtensions(QJSEngine::Extension::AllExtensions);
}

bool Interpreter::reloadInterpreter(const QString runtime)
{
    Q_ASSERT(m_pInstance->thread() == QThread::currentThread());
    CONSOLE_PRINT_MODULE("Reloading interpreter", GameConsole::eDEBUG, GameConsole::eJavaScript);
    auto* pParent = m_pInstance->parent();
    // Detach surviving JsThis indices synchronously because MemoryManagement::deleter defers ~Interpreter via deleteLater().
    m_pInstance->shutdownForRelease();
    m_pInstance.reset();
    m_pInstance = MemoryManagement::create<Interpreter>(pParent);
    m_pInstance->init();
    bool success = m_pInstance->loadScript(runtime, "Interpreter Runtime");
    if (!success)
    {
        QFile file("scriptDumb.js");
        if (file.open(QIODevice::WriteOnly))
        {
            file.write(runtime.toUtf8());
            file.close();
        }
        else
        {
            CONSOLE_PRINT("Failed to open file " + file.fileName(), GameConsole::eERROR);
        }
    }
    return success;
}

void Interpreter::shutdownForRelease()
{
    m_argScratchPool.clear();
    m_argScratchDepth = 0;
    m_internedStrings.clear();
    m_internedStringCount = 0;
    m_vanillaFastPaths.clearForShutdown();
    m_callbackRegistry.clearForShutdown();
    m_globalObject = QJSValue();
    m_boundMap = nullptr;
    m_mapGlobalClean = false;
    resetOwnedObjects();
    m_jsObjects.clear();
}

Interpreter::~Interpreter()
{
    shutdownForRelease();
    // free memory
    collectGarbage();
}

void Interpreter::release()
{
    if (m_pInstance != nullptr)
    {
        m_pInstance->shutdownForRelease();
        m_pInstance.reset();
    }
}

QJSValue Interpreter::registerOwnedJsObject(QObject* pObject, JsThis* pThis)
{
    const std::size_t existingIdx = pThis->ownedObjectIndex();
    if (existingIdx != JsThis::INVALID_OWNED_OBJECT_INDEX)
    {
        if (existingIdx < m_ownedObjects.size() && m_ownedObjects[existingIdx].pThis == pThis)
        {
            m_ownedObjects[existingIdx].pObject = pObject;
            return newQObject(pObject);
        }
        CONSOLE_PRINT("JsThis double-registration index mismatch", GameConsole::eERROR);
    }
    pThis->setOwnedObjectIndex(m_ownedObjects.size());
    m_ownedObjects.push_back({pObject, pThis});
    return newQObject(pObject);
}

void Interpreter::unregisterOwnedJsObject(JsThis* pThis)
{
    const std::size_t idx = pThis->ownedObjectIndex();
    if (idx == JsThis::INVALID_OWNED_OBJECT_INDEX)
    {
        return;
    }
    if (idx >= m_ownedObjects.size() || m_ownedObjects[idx].pThis != pThis)
    {
        CONSOLE_PRINT("JsThis unregister index mismatch", GameConsole::eERROR);
        pThis->setOwnedObjectIndex(JsThis::INVALID_OWNED_OBJECT_INDEX);
        return;
    }
    const std::size_t lastIdx = m_ownedObjects.size() - 1;
    if (idx != lastIdx)
    {
        m_ownedObjects[idx] = m_ownedObjects[lastIdx];
        m_ownedObjects[idx].pThis->setOwnedObjectIndex(idx);
    }
    m_ownedObjects.pop_back();
    pThis->setOwnedObjectIndex(JsThis::INVALID_OWNED_OBJECT_INDEX);
}

void Interpreter::resetOwnedObjects()
{
    for (auto & entry : m_ownedObjects)
    {
        entry.pThis->clearJsThisOnEngineRelease();
    }
    m_ownedObjects.clear();
}

void Interpreter::init()
{
    m_globalObject = globalObject();
    m_mapGlobalName = QStringLiteral("map");
    m_boundMap = nullptr;
    m_mapGlobalClean = false;
    const std::uint64_t epoch = s_scriptEpoch.fetch_add(1, std::memory_order_release) + 1;
    m_callbackRegistry.attachEngine(this, m_globalObject, epoch);
    m_vanillaFastPaths.attachEngine(this, &m_callbackRegistry, m_globalObject, epoch);
    Mainapp* pApp = Mainapp::getInstance();

    QJSValue globals = newQObject(GlobalUtils::getInstance());
    globalObject().setProperty("globals", globals);
    m_scriptFunctionSource = MemoryManagement::create<ScriptFunctionSource>(this);
    QJSValue scriptFunctionSource = newQObject(m_scriptFunctionSource.get());
    globalObject().setProperty("scriptFunctionSource", scriptFunctionSource);
    QJSValue audio = newQObject(pApp->getAudioManager());
    globalObject().setProperty("audio", audio);
    QJSValue console = newQObject(GameConsole::getInstance());
    globalObject().setProperty("GameConsole", console);
    globalObject().setProperty("console", console);
    QJSValue fontManager = newQObject(FontManager::getInstance());
    globalObject().setProperty("FontManager", fontManager);
    QJSValue settings = newQObject(Settings::getInstance());
    globalObject().setProperty("settings", settings);
    QJSValue userdata = newQObject(Userdata::getInstance());
    globalObject().setProperty("userdata", userdata);
    QJSValue coSpriteManager = newQObject(COSpriteManager::getInstance());
    globalObject().setProperty("coSpriteManager", coSpriteManager);
    QJSValue unitSpriteManager = newQObject(UnitSpriteManager::getInstance());
    globalObject().setProperty("unitSpriteManager", unitSpriteManager);
    QJSValue buildingspritemanager = newQObject(BuildingSpriteManager::getInstance());
    globalObject().setProperty("buildingSpriteManager", buildingspritemanager);
    QJSValue terrainSpriteManager = newQObject(TerrainManager::getInstance());
    globalObject().setProperty("terrainSpriteManager", terrainSpriteManager);
    QJSValue coPerkSpriteManager = newQObject(COPerkManager::getInstance());
    globalObject().setProperty("coPerkSpriteManager", coPerkSpriteManager);
    QJSValue gameRuleManager = newQObject(GameRuleManager::getInstance());
    globalObject().setProperty("gameRuleManager", gameRuleManager);
    QJSValue weaponManager = newQObject(WeaponManager::getInstance());
    globalObject().setProperty("weaponManager", weaponManager);
    QJSValue movementTableManager = newQObject(MovementTableManager::getInstance());
    globalObject().setProperty("movementTableManager", movementTableManager);

#ifdef COW_COUNTERPOINT_TESTING
    if (qEnvironmentVariable("COW_COUNTERPOINT_TEST") == QStringLiteral("1"))
    {
        auto* pTestSupport = new CounterpointTestSupport(this);
        setCppOwnerShip(pTestSupport);
        globalObject().setProperty(QStringLiteral("counterpointTest"), newQObject(pTestSupport));
    }
#endif

#ifdef COW_AI_ARENA_TESTING
    if (qEnvironmentVariable(AiArenaTestSupport::ENVIRONMENT_FLAG) == QStringLiteral("1"))
    {
        auto* pTestSupport = new AiArenaTestSupport(this);
        setCppOwnerShip(pTestSupport);
        globalObject().setProperty(AiArenaTestSupport::JS_GLOBAL_NAME, newQObject(pTestSupport));
    }
#endif

    GameEnums::registerEnums();

    installExtensions(QJSEngine::Extension::AllExtensions);
}

QString Interpreter::getRuntimeData()
{
    if (m_runtimeData.isEmpty())
    {
        CONSOLE_PRINT("Trying to access not loaded runtime data in no ui mode", GameConsole::eFATAL);
    }
    return m_runtimeData;
}

bool Interpreter::openScript(const QString & script, bool setup)
{
    bool success = false;
    QFile scriptFile(script);
    if (!scriptFile.open(QIODevice::ReadOnly))
    {
        QString error = "Error: attemp to read file " + script + " which could not be opened.";
        CONSOLE_PRINT(error, GameConsole::eERROR);
    }
    else if (!scriptFile.exists())
    {
        QString error = "Error: unable to open non existing file " + script + ".";
        CONSOLE_PRINT(error, GameConsole::eERROR);
    }
    else
    {
        CONSOLE_PRINT_MODULE("Loading script " + script, GameConsole::eDEBUG, GameConsole::eJavaScript);
        QTextStream stream(&scriptFile);
        QString contents = stream.readAll();
        if (setup)
        {
            m_runtimeData += ScriptFunctionSource::simplifyLines(contents);
        }
        scriptFile.close();
        // QJSEngine drops the name of a qrc script when the path starts with a doubled slash
        const QString scriptName = GlobalUtils::collapseDoubleSlashes(script);
        m_scriptFunctionSource->storeScriptText(scriptName, contents);
        ++m_realmEntries;
        m_mapGlobalClean = false;
        QJSValue value = evaluate(contents, scriptName);
        m_mapGlobalClean = false;
        invalidateScriptEpoch();
        if (value.isError())
        {
            printError(value);
        }
        else
        {
            m_vanillaFastPaths.onScriptLoaded(script, VirtualPaths::isModPath(script));
            success = true;
        }
    }
    return success;
}

bool Interpreter::loadScript(const QString & content, const QString & script)
{
    bool success = false;
    CONSOLE_PRINT_MODULE("Interpreter::loadScript: " + script, GameConsole::eDEBUG, GameConsole::eJavaScript);
    const QString scriptName = GlobalUtils::collapseDoubleSlashes(script);
    m_scriptFunctionSource->storeScriptText(scriptName, content);
    ++m_realmEntries;
    m_mapGlobalClean = false;
    QJSValue value = evaluate(content, scriptName);
    m_mapGlobalClean = false;
    invalidateScriptEpoch();
    if (value.isError())
    {
        printError(value);
    }
    else
    {
        success = true;
    }
    return success;
}

QJSValue Interpreter::doFunction(const QString & func, const QJSValueList& args)
{
    clearJsStack();
    QJSValue funcPointer = m_globalObject.property(func);
    ++m_inJsCall;
    ++m_realmEntries;
    m_mapGlobalClean = false;
    QJSValue ret = funcPointer.call(args);
    m_mapGlobalClean = false;
    exitJsCall();
    if (ret.isError())
    {
        QString error = ret.toString() + " in File: " +
                        ret.property("fileName").toString() + " at Line: " +
                        ret.property("lineNumber").toString();
        printError(error);
    }
    return ret;
}

QJSValue Interpreter::doFunction(const QString & obj, const QString & func, const QJSValueList& args)
{
    QJSValue ret;
    clearJsStack();
    FallbackLookupResult resolved = m_callbackRegistry.lookupFallback(obj, func);
    if (resolved.state == CallbackLookupState::Callable)
    {
        QJSValue funcPointer = resolved.handle;
        ++m_inJsCall;
        ++m_realmEntries;
        m_mapGlobalClean = false;
        ret = funcPointer.call(args);
        m_mapGlobalClean = false;
        exitJsCall();
        if (ret.isError())
        {
            QString error = ret.toString() + " in File: " +
                            ret.property("fileName").toString() + " at Line: " +
                            ret.property("lineNumber").toString();
            printError(error);
        }
    }
    return ret;
}

bool Interpreter::exists(const QString & object)
{
    return m_globalObject.property(object).isObject();
}

bool Interpreter::exists(const QString & object, const QString & function)
{
    return m_callbackRegistry.lookupFallback(object, function).state == CallbackLookupState::Callable;
}

QJSValue Interpreter::doString(const QString & task)
{
    clearJsStack();
    ++m_inJsCall;
    ++m_realmEntries;
    m_mapGlobalClean = false;
    QJSValue value = evaluate(task, "GameCode");
    m_mapGlobalClean = false;
    invalidateScriptEpoch();
    exitJsCall();
    if (value.isError())
    {
        printError(value);
    }
    return value;
}

void Interpreter::printError(const QJSValue & value)
{
    QString error = "";
    error += value.toString() + " in File: " +
             value.property("fileName").toString() + " at Line: " +
             value.property("lineNumber").toString();
    error += "\nStack:\n" + value.property("stack").toString() + "\n";
    printError(error);
}

void Interpreter::pushInt(const QString & name, qint32 value)
{
    ++m_realmEntries;
    globalObject().setProperty(name, value);
    invalidateScriptEpoch();
}

void Interpreter::pushDouble(const QString & name, double value)
{
    ++m_realmEntries;
    globalObject().setProperty(name, value);
    invalidateScriptEpoch();
}

void Interpreter::pushString(const QString & name, const QString & value)
{
    ++m_realmEntries;
    globalObject().setProperty(name, value);
    invalidateScriptEpoch();
}

void Interpreter::pushObject(const QString & name, QObject* object)
{
    ++m_realmEntries;
    QJSValue newQObj = newQObject(object);
    globalObject().setProperty(name, newQObj);
    invalidateScriptEpoch();
}

void Interpreter::setCppOwnerShip(QObject* object)
{
    QJSEngine::setObjectOwnership(object, QJSEngine::ObjectOwnership::CppOwnership);
}

qint32 Interpreter::getGlobalInt(const QString & var)
{
    qint32 ret = 0;
    QJSValue value = globalObject().property(var);
    if (!value.isNumber())
    {
        QString error = "Error: attemp to read " + var + "which is not from type number.";
        CONSOLE_PRINT(error, GameConsole::eERROR);
    }
    else
    {
        ret = value.toInt();
    }
    return ret;
}

bool Interpreter::getGlobalBool(const QString & var)
{
    bool ret = 0;
    QJSValue value = globalObject().property(var);
    if (!value.isBool())
    {
        QString error = "Error: attemp to read " + var + "which is not from type bool.";
        CONSOLE_PRINT(error, GameConsole::eERROR);
    }
    else
    {
        ret = value.toBool();
    }
    return ret;
}

double Interpreter::getGlobalDouble(const QString & var)
{
    double ret = 0;
    QJSValue value = globalObject().property(var);
    if (!value.isNumber())
    {
        QString error = "Error: attemp to read " + var + "which is not from type number.";
        CONSOLE_PRINT(error, GameConsole::eERROR);
    }
    else
    {
        ret = value.toNumber();
    }
    return ret;
}

QString Interpreter::getGlobalString(const QString & var)
{
    QString ret = "";
    QJSValue value = globalObject().property(var);
    if (!value.isString())
    {
        QString error = "Error: attemp to read " + var + "which is not from type QString.";
        CONSOLE_PRINT(error, GameConsole::eERROR);
    }
    else
    {
        ret = value.toString();
    }
    return ret;
}

QJSValue Interpreter::getGlobal(const QString & var)
{
    ++m_realmEntries;
    QJSValue value = globalObject().property(var);
    return value;
}

void Interpreter::setGlobal(const QString & var, const QJSValue & obj)
{
    ++m_realmEntries;
    m_globalObject.setProperty(var, obj);
    m_mapGlobalClean = false;
    invalidateScriptEpoch();
}

void Interpreter::deleteObject(const QString & name, bool collect)
{
    QString order = "Global[\"" + name + "\"] = null;\nGlobal[\"" + name + "\"] = undefined;";
    doString(order);
    if (collect)
    {
        collectGarbage();
    }
}

void Interpreter::networkGameFinished(qint32 value, QString id)
{
    QString obj = "Init";
    QString func = "onRemoteGameFinished";
    if (exists(obj, func))
    {
        QJSValueList args({value,
                           id,});
        doFunction(obj, func, args);
    }
}

bool Interpreter::getInJsCall() const
{
    return m_inJsCall > 0;
}

std::uint64_t Interpreter::scriptEpoch() const
{
    return currentScriptEpoch();
}

std::uint64_t Interpreter::currentScriptEpoch()
{
    return s_scriptEpoch.load(std::memory_order_acquire);
}

void Interpreter::invalidateScriptEpoch()
{
    const std::uint64_t nextEpoch = s_scriptEpoch.fetch_add(1, std::memory_order_release) + 1;
    if (m_pInstance.get() != nullptr && QThread::currentThread() == m_pInstance->thread())
    {
        m_pInstance->m_callbackRegistry.invalidate(nextEpoch);
        m_pInstance->m_vanillaFastPaths.invalidate(nextEpoch);
        m_pInstance->m_mapGlobalClean = false;
    }
}

JsCallbackRegistry& Interpreter::callbackRegistry()
{
    Q_ASSERT(thread() == QThread::currentThread());
    return m_callbackRegistry;
}

JsVanillaFastPaths& Interpreter::vanillaFastPaths()
{
    Q_ASSERT(thread() == QThread::currentThread());
    return m_vanillaFastPaths;
}

QJSValue Interpreter::tryResolveSlot(JsObjectRef& ref, const QString& objectId, JsCallbackId id)
{
    Q_ASSERT(thread() == QThread::currentThread());
    return m_callbackRegistry.tryResolveSlot(ref, objectId, id);
}

QJSValue Interpreter::tryResolveSlot(const QString& objectId, JsCallbackId id)
{
    Q_ASSERT(thread() == QThread::currentThread());
    return m_callbackRegistry.tryResolveSlot(objectId, id);
}

Interpreter::ScopedArgScratchGuard::ScopedArgScratchGuard(Interpreter* interpreter, std::size_t scratchDepth)
    : pInterpreter(interpreter),
      depth(scratchDepth)
{
}

Interpreter::ScopedArgScratchGuard::~ScopedArgScratchGuard()
{
    pInterpreter->releaseArgScratch(depth);
}

QJSValue Interpreter::invokeResolved(const QJSValue& func)
{
    Q_ASSERT(thread() == QThread::currentThread());
    const std::size_t depth = acquireArgScratch();
    ScopedArgScratchGuard guard(this, depth);
    return invokeResolvedAtDepth(func, depth);
}

std::size_t Interpreter::acquireArgScratch()
{
    Q_ASSERT(thread() == QThread::currentThread());
    const std::size_t depth = m_argScratchDepth++;
    if (depth >= m_argScratchPool.size())
    {
        m_argScratchPool.emplace_back();
    }
    m_argScratchPool[depth].resize(0);
    return depth;
}

void Interpreter::releaseArgScratch(std::size_t depth)
{
    Q_ASSERT(thread() == QThread::currentThread());
    m_argScratchPool[depth].resize(0);
    --m_argScratchDepth;
}

QJSValue Interpreter::invokeResolvedAtDepth(const QJSValue& func, std::size_t depth)
{
    Q_ASSERT(thread() == QThread::currentThread());
    clearJsStack();
    ++m_inJsCall;
    ++m_realmEntries;
    m_mapGlobalClean = false;
    QJSValue ret = func.call(m_argScratchPool[depth]);
    m_mapGlobalClean = false;
    exitJsCall();
    if (ret.isError())
    {
        QString error = ret.toString() + " in File: " +
                        ret.property("fileName").toString() + " at Line: " +
                        ret.property("lineNumber").toString();
        printError(error);
    }
    return ret;
}

QJSValue Interpreter::internString(const QString& text)
{
    Q_ASSERT(thread() == QThread::currentThread());
    if (text.isEmpty())
    {
        return QJSValue(text);
    }
    if (m_internedStrings.empty())
    {
        m_internedStrings.resize(INITIAL_INTERNED_STRING_CAPACITY);
    }
    const std::uint64_t hash = static_cast<std::uint64_t>(qHash(text));
    std::size_t mask = m_internedStrings.size() - 1;
    std::size_t slot = static_cast<std::size_t>(hash) & mask;
    while (m_internedStrings[slot].occupied)
    {
        if (m_internedStrings[slot].hash == hash && m_internedStrings[slot].key == text)
        {
            return m_internedStrings[slot].value;
        }
        slot = (slot + 1) & mask;
    }
    if (m_internedStringCount >= MAX_INTERNED_STRINGS)
    {
        return QJSValue(text);
    }
    if ((m_internedStringCount + 1) * INTERNED_LOAD_DENOMINATOR >= m_internedStrings.size() * INTERNED_LOAD_NUMERATOR)
    {
        rehashInternedStrings(m_internedStrings.size() * 2);
        mask = m_internedStrings.size() - 1;
        slot = static_cast<std::size_t>(hash) & mask;
        while (m_internedStrings[slot].occupied)
        {
            slot = (slot + 1) & mask;
        }
    }
    QJSValue interned = QJSManagedValue(text, this).toJSValue();
    m_internedStrings[slot] = InternedStringEntry{text, hash, interned, true};
    ++m_internedStringCount;
    return interned;
}

void Interpreter::rehashInternedStrings(std::size_t newCapacity)
{
    std::vector<InternedStringEntry> next(newCapacity);
    const std::size_t mask = newCapacity - 1;
    for (InternedStringEntry& entry : m_internedStrings)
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
    m_internedStrings = std::move(next);
}

QStringList Interpreter::toStringList(const QJSValue& value)
{
    if (value.isArray())
    {
        return qjsvalue_cast<QStringList>(value);
    }
    if (value.isString())
    {
        return QStringList{value.toString()};
    }
    if (value.isObject())
    {
        return value.toVariant().toStringList();
    }
    return QStringList();
}

QJSValue & Interpreter::bindMapJsThis(GameMap* pMap)
{
    Q_ASSERT(thread() == QThread::currentThread());
    QJSValue & jsThis = pMap->getJsThis();
    if (!m_mapGlobalClean || m_boundMap != pMap)
    {
        m_globalObject.setProperty(m_mapGlobalName, jsThis);
        m_boundMap = pMap;
        m_mapGlobalClean = true;
    }
    return jsThis;
}

void Interpreter::unbindMap(const GameMap* pMap)
{
    if (m_pInstance.get() != nullptr && QThread::currentThread() == m_pInstance->thread() && m_pInstance->m_boundMap == pMap)
    {
        m_pInstance->m_boundMap = nullptr;
        m_pInstance->m_mapGlobalClean = false;
    }
}

void Interpreter::trackJsObject(spQObject pObj)
{
    if (m_inJsCall > 0)
    {
        m_jsObjects.push_back(pObj);
    }
}

void Interpreter::printError(const QString & msg)
{
    CONSOLE_PRINT_MODULE(msg, GameConsole::eERROR, GameConsole::eJavaScript);
}
