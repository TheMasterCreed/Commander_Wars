#include "coreengine/scriptvariables.h"
#include "coreengine/interpreter.h"
#include "coreengine/memorymanagement.h"

ScriptVariables::ScriptVariables()
{
#ifdef GRAPHICSUPPORT
    setObjectName("ScriptVariables");
#endif
    Interpreter::setCppOwnerShip(this);
}

std::size_t ScriptVariables::totalCount() const
{
    return m_inlineCount + m_overflowVars.size();
}

const spScriptVariable & ScriptVariables::variableAt(std::size_t index) const
{
    if (index < m_inlineCount)
    {
        return m_inlineVars[index];
    }
    return m_overflowVars[index - m_inlineCount];
}

void ScriptVariables::rebuildIndex()
{
    m_index.clear();
    if (m_overflowVars.empty())
    {
        return;
    }
    const std::size_t total = totalCount();
    m_index.reserve(static_cast<qsizetype>(total));
    for (std::size_t i = 0; i < total; ++i)
    {
        const QString varId = variableAt(i)->getId();
        if (!m_index.contains(varId))
        {
            m_index.insert(varId, i);
        }
    }
}

void ScriptVariables::appendVariable(spScriptVariable pVar, bool updateIndex)
{
    if (m_inlineCount < INLINE_CAPACITY)
    {
        m_inlineVars[m_inlineCount] = std::move(pVar);
        ++m_inlineCount;
        return;
    }
    const bool firstOverflow = m_overflowVars.empty();
    const std::size_t logicalIdx = m_inlineCount + m_overflowVars.size();
    const QString varId = pVar->getId();
    m_overflowVars.push_back(std::move(pVar));
    if (updateIndex)
    {
        if (firstOverflow)
        {
            rebuildIndex();
        }
        else if (!m_index.contains(varId))
        {
            m_index.insert(varId, logicalIdx);
        }
    }
}

void ScriptVariables::serializeObject(QDataStream& pStream) const
{
    serializeObject(pStream, false);
}

void ScriptVariables::serializeObject(QDataStream& pStream, bool forHash) const
{
    pStream << getVersion();
    const std::size_t total = totalCount();
    if (forHash)
    {
        qint32 count = 0;
        for (std::size_t i = 0; i < total; ++i)
        {
            const auto & pVar = variableAt(i);
            if (pVar->getModified())
            {
                pVar->serializeObject(pStream);
                ++count;
            }
        }
        pStream << count;
    }
    else
    {
        pStream << static_cast<qint32>(total);
        for (std::size_t i = 0; i < total; ++i)
        {
            variableAt(i)->serializeObject(pStream);
        }
    }
}

void ScriptVariables::deserializeObject(QDataStream& pStream)
{
    qint32 version = 0;
    pStream >> version;
    qint32 size = 0;
    pStream >> size;
    clear();
    if (size > static_cast<qint32>(INLINE_CAPACITY))
    {
        m_overflowVars.reserve(static_cast<std::size_t>(size) - INLINE_CAPACITY);
    }
    for (qint32 i = 0; i < size; i++)
    {
        spScriptVariable pVar = MemoryManagement::create<ScriptVariable>();
        pVar->deserializeObject(pStream);
        appendVariable(std::move(pVar), false);
    }
    if (!m_overflowVars.empty())
    {
        rebuildIndex();
    }
}

ScriptVariable* ScriptVariables::createVariable(const QString & id)
{
    spScriptVariable pVar = getSpVariable(id);
    if (pVar.get() == nullptr)
    {
        pVar = MemoryManagement::create<ScriptVariable>(id);
        ScriptVariable* pRaw = pVar.get();
        appendVariable(std::move(pVar), true);
        return pRaw;
    }
    return pVar.get();
}

void ScriptVariables::deleteVariable(const QString & id)
{
    if (m_overflowVars.empty())
    {
        std::size_t writeIdx = 0;
        for (std::size_t i = 0; i < m_inlineCount; ++i)
        {
            if (m_inlineVars[i]->getId() != id)
            {
                if (writeIdx != i)
                {
                    m_inlineVars[writeIdx] = std::move(m_inlineVars[i]);
                }
                ++writeIdx;
            }
        }
        for (std::size_t i = writeIdx; i < m_inlineCount; ++i)
        {
            m_inlineVars[i].reset();
        }
        m_inlineCount = writeIdx;
        return;
    }

    if (!m_index.contains(id))
    {
        return;
    }

    std::size_t inlineWrite = 0;
    for (std::size_t i = 0; i < m_inlineCount; ++i)
    {
        if (m_inlineVars[i]->getId() != id)
        {
            if (inlineWrite != i)
            {
                m_inlineVars[inlineWrite] = std::move(m_inlineVars[i]);
            }
            ++inlineWrite;
        }
    }

    std::size_t overflowWrite = 0;
    for (std::size_t i = 0; i < m_overflowVars.size(); ++i)
    {
        if (m_overflowVars[i]->getId() != id)
        {
            if (inlineWrite < INLINE_CAPACITY)
            {
                m_inlineVars[inlineWrite] = std::move(m_overflowVars[i]);
                ++inlineWrite;
            }
            else
            {
                if (overflowWrite != i)
                {
                    m_overflowVars[overflowWrite] = std::move(m_overflowVars[i]);
                }
                ++overflowWrite;
            }
        }
    }
    for (std::size_t i = inlineWrite; i < m_inlineCount; ++i)
    {
        m_inlineVars[i].reset();
    }
    m_inlineCount = inlineWrite;
    m_overflowVars.resize(overflowWrite);
    rebuildIndex();
}

spScriptVariable ScriptVariables::getSpVariable(const QString & id)
{
    if (m_overflowVars.empty())
    {
        for (std::size_t i = 0; i < m_inlineCount; ++i)
        {
            if (m_inlineVars[i]->getId() == id)
            {
                return m_inlineVars[i];
            }
        }
        return spScriptVariable();
    }
    auto iter = m_index.constFind(id);
    if (iter != m_index.constEnd())
    {
        return variableAt(iter.value());
    }
    return spScriptVariable();
}

ScriptVariable* ScriptVariables::getVariable(const QString & id)
{
    return getSpVariable(id).get();
}

void ScriptVariables::clear()
{
    for (std::size_t i = 0; i < m_inlineCount; ++i)
    {
        m_inlineVars[i].reset();
    }
    m_inlineCount = 0;
    m_overflowVars.clear();
    m_index.clear();
}
