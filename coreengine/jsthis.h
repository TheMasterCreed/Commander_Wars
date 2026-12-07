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

    static constexpr QJSValue & getJsThis(JsThis * me)
    {
        if (me == nullptr)
        {
            return m_null;
        }
        else
        {
            return me->getJsThis();
        }
    }
    static void setupJsThis(QObject* object, JsThis* me)
    {
        me->setupJsThis(object);
    }
protected:
    void setupJsThis(QObject * me);
private:
    friend class Interpreter;
    inline QJSValue & getJsThis()
    {
        return m_jsThis;
    }
    std::size_t ownedObjectIndex() const;
    void setOwnedObjectIndex(std::size_t index);
protected:
    QJSValue m_jsThis;
    static QJSValue m_null;
private:
    std::size_t m_ownedObjectIndex{INVALID_OWNED_OBJECT_INDEX};
};

