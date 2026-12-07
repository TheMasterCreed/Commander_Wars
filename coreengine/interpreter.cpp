#include "coreengine/interpreter.h"
#include "coreengine/globalutils.h"
#include "coreengine/scriptfunctionsource.h"
#include "coreengine/audiomanager.h"
#include "coreengine/userdata.h"
#include "coreengine/gameconsole.h"

#include "resource_management/fontmanager.h"
#include "resource_management/cospritemanager.h"
#include "resource_management/terrainmanager.h"
#include "resource_management/buildingspritemanager.h"
#include "resource_management/coperkmanager.h"
#include "resource_management/unitspritemanager.h"
#include "resource_management/gamerulemanager.h"

#include <QDir>
#include <QTextStream>
#include <QThread>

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
    // Destroy tracked temporaries before snapshotting so dead JsThis objects unregister first.
    m_pInstance->m_jsObjects.clear();
    auto reloadObjects = m_pInstance->m_ownedObjects;
    auto* pParent = m_pInstance->parent();
    m_pInstance.reset();
    m_pInstance = MemoryManagement::create<Interpreter>(pParent);
    m_pInstance->init();
    m_pInstance->m_ownedObjects.reserve(reloadObjects.size());
    for (auto & obj : reloadObjects)
    {
        JsThis::setupJsThis(obj.pObject, obj.pThis);
    }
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

Interpreter::~Interpreter()
{
    // Reset owned indices before clearing tracked objects so surviving JsThis instances cannot keep stale indices.
    resetOwnedObjects();
    m_jsObjects.clear();
    // free memory
    collectGarbage();
}

void Interpreter::release()
{
    if (m_pInstance != nullptr)
    {
        m_pInstance->m_jsObjects.clear();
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
        entry.pThis->setOwnedObjectIndex(JsThis::INVALID_OWNED_OBJECT_INDEX);
    }
    m_ownedObjects.clear();
}

void Interpreter::init()
{
    invalidateScriptEpoch();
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
        QJSValue value = evaluate(contents, scriptName);
        invalidateScriptEpoch();
        if (value.isError())
        {
            printError(value);
        }
        else
        {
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
    QJSValue value = evaluate(content, scriptName);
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

QJSValue Interpreter::doString(const QString & task)
{
    clearJsStack();
    ++m_inJsCall;
    QJSValue value = evaluate(task, "GameCode");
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
    globalObject().setProperty(name, value);
    invalidateScriptEpoch();
}

void Interpreter::pushDouble(const QString & name, double value)
{
    globalObject().setProperty(name, value);
    invalidateScriptEpoch();
}

void Interpreter::pushString(const QString & name, const QString & value)
{
    globalObject().setProperty(name, value);
    invalidateScriptEpoch();
}

void Interpreter::pushObject(const QString & name, QObject* object)
{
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
    QJSValue value = globalObject().property(var);
    return value;
}

void Interpreter::setGlobal(const QString & var, const QJSValue & obj)
{
    globalObject().setProperty(var, obj);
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
    s_scriptEpoch.fetch_add(1, std::memory_order_release);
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
