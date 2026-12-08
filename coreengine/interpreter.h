#ifndef INTERPRETER_H
#define INTERPRETER_H

#include <QObject>
#include <QQmlEngine>
#include <QVector>
#include <atomic>
#include <cstdint>
#include <deque>
#include <utility>
#include <QThread>
#include <vector>
#include <QCoreApplication>
#include <QElapsedTimer>
#include "coreengine/jscallbackregistry.h"
#include "coreengine/jsvanillafastpaths.h"
#include "coreengine/jsthis.h"

class GameMap;

using spQObject = std::shared_ptr<QObject>;

class ScriptFunctionSource;
using spScriptFunctionSource = std::shared_ptr<ScriptFunctionSource>;

class Interpreter;
using spInterpreter = std::shared_ptr<Interpreter>;
/**
 * @brief The Interpreter class java-script interpreter with easy access functions
 */
class Interpreter final : public QJSEngine
{
    Q_OBJECT
    struct JsThisData
    {
        QObject* pObject{nullptr};
        JsThis* pThis{nullptr};
    };
    struct ScopedArgScratchGuard
    {
        Interpreter* pInterpreter{nullptr};
        std::size_t depth{0};
        ScopedArgScratchGuard(Interpreter* interpreter, std::size_t scratchDepth);
        ~ScopedArgScratchGuard();
    };
public:
    static Interpreter* getInstance()
    {
        Q_ASSERT(m_pInstance->thread() == QThread::currentThread());
        return m_pInstance.get();
    }
    static bool exists()
    {
        return m_pInstance.get() != nullptr;
    }
    static bool isCurrentThreadOwner()
    {
        return exists() && m_pInstance->thread() == QThread::currentThread();
    }
    static Interpreter* createInstance(QObject* pParent);
    virtual ~Interpreter();
    static void release();

    static void setCppOwnerShip(QObject* object);
    /**
     * @brief getRuntimeData
     * @return
     */
    QString getRuntimeData();
    /**
     * @brief reloadInterpreter
     * @param runtime
     */
    static bool reloadInterpreter(QString runtime);

    bool getInJsCall() const;
    // Counts every interpreter path that runs script or writes or exposes a global binding.
    quint64 getRealmEntries() const
    {
        return m_realmEntries;
    }
    void trackJsObject(spQObject pObj);
    std::uint64_t scriptEpoch() const;
    static std::uint64_t currentScriptEpoch();
    static void invalidateScriptEpoch();

    JsCallbackRegistry& callbackRegistry();
    JsVanillaFastPaths& vanillaFastPaths();
    QJSValue tryResolveSlot(JsObjectRef& ref, const QString& objectId, JsCallbackId id);
    QJSValue tryResolveSlot(const QString& objectId, JsCallbackId id);
    QJSValue invokeResolved(const QJSValue& func);
    template <typename... Args>
    QJSValue invokeResolved(const QJSValue& func, Args&&... args)
    {
        const std::size_t depth = acquireArgScratch();
        ScopedArgScratchGuard guard(this, depth);
        QJSValueList& scratch = m_argScratchPool[depth];
        (scratch.append(QJSValue(std::forward<Args>(args))), ...);
        return invokeResolvedAtDepth(func, depth);
    }

    QJSValue internString(const QString& text);
    static QStringList toStringList(const QJSValue& value);
    QJSValue & bindMapJsThis(GameMap* pMap);
    static void unbindMap(const GameMap* pMap);

    template<typename _TType, template<typename T> class _TVectorList>
    QJSValue arraytoJSValue(const _TVectorList<_TType> & array)
    {
        QJSValue jsArray = newArray(array.size());
        for (qint32 i = 0; i < array.size(); i++)
        {
            if constexpr (std::is_same<_TType, QPoint>::value)
            {
                jsArray.setProperty(i, toScriptValue(array[i]));
            }
            else
            {
                jsArray.setProperty(i, array[i]);
            }
        }
        return jsArray;
    }

    void threadProcessEvents()
    {
        Q_ASSERT(m_inJsCall == 0);
        QCoreApplication::processEvents(QEventLoop::ProcessEventsFlag::AllEvents, 5);
    }

signals:
    void sigNetworkGameFinished(qint32 value, QString id);
public slots:
    bool openScript(const QString & script, bool setup);
    bool loadScript(const QString & content, const QString & script);
    QJSValue doFunction(const QString & func, const QJSValueList& args = QJSValueList());
    QJSValue doFunction(const QString & obj, const QString & func, const QJSValueList& args = QJSValueList());
    /**
     * @brief doString immediately interprates the string with the javascript-interpreter
     * @param task string parsed to the interpreter
     */
    QJSValue doString(const QString & task);
    /**
     * @brief pushInt
     * @param value
     */
    void pushInt(const QString & name, qint32 value);
    void pushDouble(const QString & name, double value);
    void pushString(const QString & name, const QString & value);
    void pushObject(const QString & name, QObject* object);
    inline QJSValue newQObject(QObject* object)
    {
        return QJSEngine::newQObject(object);
    }
    void deleteObject(const QString & name, bool collect = true);

    qint32 getGlobalInt(const QString & var);
    bool getGlobalBool(const QString & var);
    double getGlobalDouble(const QString & var);
    QString getGlobalString(const QString & var);
    QJSValue getGlobal(const QString & var);
    void setGlobal(const QString & var, const QJSValue & obj);
    /**
     * @brief exists checks if the js object exists
     * @param object
     * @return
     */
    bool exists(const QString & object);
    /**
     * @brief exists checks if the js object and function exists
     * @param object
     * @return
     */
    bool exists(const QString & object, const QString & function);

private slots:
    void networkGameFinished(qint32 value, QString id);
private:
    friend class MemoryManagement;
    friend class JsThis;
    explicit Interpreter(QObject* pParent);    
    QJSValue registerOwnedJsObject(QObject* pObject, JsThis* pThis);
    void unregisterOwnedJsObject(JsThis* pThis);
    void resetOwnedObjects();
    void shutdownForRelease();
    /**
     * @brief init
     */
    void init();
    void exitJsCall()
    {
        --m_inJsCall;
        Q_ASSERT(m_inJsCall >= 0);
    }
    void clearJsStack()
    {
        if (m_inJsCall == 0)
        {
            m_jsObjects.clear();
        }
    }
    void printError(const QString & msg);
    void printError(const QJSValue & value);
    std::size_t acquireArgScratch();
    void releaseArgScratch(std::size_t depth);
    QJSValue invokeResolvedAtDepth(const QJSValue& func, std::size_t depth);
    void rehashInternedStrings(std::size_t newCapacity);
private:
    struct InternedStringEntry
    {
        QString key;
        std::uint64_t hash{0};
        QJSValue value;
        bool occupied{false};
    };

    static spInterpreter m_pInstance;
    static QString m_runtimeData;
    spScriptFunctionSource m_scriptFunctionSource;
    qint32 m_inJsCall{0};
    std::vector<spQObject> m_jsObjects;
    std::vector<JsThisData> m_ownedObjects;
    qint32 m_jsCallCount{0};
    quint64 m_realmEntries{0};
    QJSValue m_globalObject;
    QString m_mapGlobalName;
    const GameMap* m_boundMap{nullptr};
    bool m_mapGlobalClean{false};
    JsCallbackRegistry m_callbackRegistry;
    JsVanillaFastPaths m_vanillaFastPaths;
    std::deque<QJSValueList> m_argScratchPool;
    std::size_t m_argScratchDepth{0};
    std::vector<InternedStringEntry> m_internedStrings;
    std::size_t m_internedStringCount{0};
    static std::atomic<std::uint64_t> s_scriptEpoch;
};

#endif // INTERPRETER_H
