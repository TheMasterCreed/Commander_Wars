#include "coreengine/jsthis.h"
#include "coreengine/interpreter.h"
#include "coreengine/gameconsole.h"

QJSValue JsThis::m_null(QJSValue::NullValue);

void JsThis::setupJsThis(QObject * me)
{
    if (me != nullptr)
    {
        m_jsThis = Interpreter::getInstance()->registerOwnedJsObject(me, this);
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
