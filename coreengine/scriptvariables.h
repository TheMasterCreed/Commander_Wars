#ifndef SCRIPTVARIABLES_H
#define SCRIPTVARIABLES_H

#include <array>
#include <cstddef>
#include <vector>

#include <QHash>
#include <QObject>

#include "coreengine/scriptvariable.h"
#include "coreengine/fileserializable.h"

class ScriptVariables final : public QObject, public FileSerializable
{
    Q_OBJECT
public:
    explicit ScriptVariables();
    virtual ~ScriptVariables() = default;

    virtual void serializeObject(QDataStream& pStream) const override;
    void serializeObject(QDataStream& pStream, bool forHash) const;
    virtual void deserializeObject(QDataStream& pStream) override;
    inline virtual qint32 getVersion() const override
    {
        return 1;
    }
    spScriptVariable getSpVariable(const QString & id);
    Q_INVOKABLE ScriptVariable* createVariable(const QString & id);
    Q_INVOKABLE ScriptVariable* getVariable(const QString & id);
    Q_INVOKABLE void deleteVariable(const QString & id);
    Q_INVOKABLE void clear();
private:
    static constexpr std::size_t INLINE_CAPACITY = 4;

    std::size_t totalCount() const;
    const spScriptVariable & variableAt(std::size_t index) const;
    void appendVariable(spScriptVariable pVar, bool updateIndex);
    void rebuildIndex();

    std::array<spScriptVariable, INLINE_CAPACITY> m_inlineVars;
    std::size_t m_inlineCount{0};
    std::vector<spScriptVariable> m_overflowVars;
    QHash<QString, std::size_t> m_index;
};

Q_DECLARE_INTERFACE(ScriptVariables, "ScriptVariables");

#endif // SCRIPTVARIABLES_H
