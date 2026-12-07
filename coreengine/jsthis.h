#pragma once

#include <cstddef>
#include <limits>
#include <QJSValue>
#include <QObject>

class Interpreter;

class JsThis
{
public:
    static constexpr std::size_t INVALID_OWNED_OBJECT_INDEX = std::numeric_limits<std::size_t>::max();

    explicit JsThis() = default;
    ~JsThis();
    JsThis(const JsThis&) = delete;
    JsThis& operator=(const JsThis&) = delete;
    JsThis(JsThis&&) = delete;
    JsThis& operator=(JsThis&&) = delete;

    static QJSValue & getJsThis(JsThis * me);
    static void setupJsThis(QObject* object, JsThis* me);
    QJSValue & getJsThis();
    bool hasJsThis() const;
protected:
    void setupJsThis(QObject * me);
private:
    friend class Interpreter;
    std::size_t ownedObjectIndex() const;
    void setOwnedObjectIndex(std::size_t index);
    void clearJsThisOnEngineRelease();
protected:
    static QJSValue m_null;
private:
    QJSValue m_jsThis;
    QObject* m_pQObject{nullptr};
    std::size_t m_ownedObjectIndex{INVALID_OWNED_OBJECT_INDEX};
};

