#include "coreengine/jsthis.h"
#include "coreengine/interpreter.h"
#include "coreengine/gameconsole.h"

QJSValue JsThis::m_null(QJSValue::NullValue);

QJSValue & JsThis::getJsThis(JsThis * me)
{
    if (me == nullptr)
    {
        return m_null;
    }
    return me->getJsThis();
}

void JsThis::setupJsThis(QObject* object, JsThis* me)
{
    me->setupJsThis(object);
}

QJSValue & JsThis::getJsThis()
{
    if (m_ownedObjectIndex == INVALID_OWNED_OBJECT_INDEX &&
        m_pQObject != nullptr &&
        Interpreter::exists())
    {
        m_jsThis = Interpreter::getInstance()->registerOwnedJsObject(m_pQObject, this);
    }
    return m_jsThis;
}

bool JsThis::hasJsThis() const
{
    return m_ownedObjectIndex != INVALID_OWNED_OBJECT_INDEX;
}

void JsThis::setupJsThis(QObject * me)
{
    if (me != nullptr)
    {
        m_pQObject = me;
        if (m_ownedObjectIndex != INVALID_OWNED_OBJECT_INDEX && Interpreter::exists())
        {
            m_jsThis = Interpreter::getInstance()->registerOwnedJsObject(me, this);
        }
        else
        {
            m_jsThis = QJSValue();
        }
    }
    else
    {
        CONSOLE_PRINT_MODULE("Failed to setupJsThis", GameConsole::eDEBUG, GameConsole::eJavaScript);
    }
}

JsThis::~JsThis()
{
    if (m_ownedObjectIndex != INVALID_OWNED_OBJECT_INDEX && Interpreter::exists())
    {
        Interpreter::getInstance()->unregisterOwnedJsObject(this);
    }
}

std::size_t JsThis::ownedObjectIndex() const
{
    return m_ownedObjectIndex;
}

void JsThis::setOwnedObjectIndex(std::size_t index)
{
    m_ownedObjectIndex = index;
}

void JsThis::clearJsThisOnEngineRelease()
{
    m_ownedObjectIndex = INVALID_OWNED_OBJECT_INDEX;
    m_jsThis = QJSValue();
}
