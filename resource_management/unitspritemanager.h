#ifndef UNITSPRITEMANAGER_H
#define UNITSPRITEMANAGER_H

#include <cstddef>
#include <vector>

#include "game/unit.h"

#include "resource_management/ressourcemanagement.h"

class UnitSpriteManager final : public QObject, public RessourceManagement<UnitSpriteManager>
{
    Q_OBJECT
public:
    void reset() override;
    void createBaseDamageTable();
    qint32 getBaseDamage(Unit* pAttacker, Unit* pDefender) const;
    qint32 getBaseDamage(qint32 attackerIdx, qint32 defenderIdx) const;
    /**
     * @brief getUnitType
     * @param i
     * @return
     */
    qint32 getUnitType(qint32 i);
    /**
     * @brief UnitSpriteManager::getUnitType
     * @param id
     * @return
     */
    qint32 getUnitType(const QString & id);
    /**
     * @brief getMovementType
     * @param id
     * @return
     */
    QString getMovementType(const QString & id);
    /**
     * @brief getUnitTypeText
     * @param type
     * @return
     */
    static QString getUnitTypeText(qint32 type);
public slots:
    void removeRessource(QString id);
    /**
     * @brief getUnitsSorted
     * @return
     */
    QStringList getUnitsSorted();
    /**
     * @brief getCount
     * @return
     */
    qint32 getUnitCount()
    {
        return m_loadedRessources.size();
    }
protected:
    friend MemoryManagement;
    UnitSpriteManager();
private:
    virtual ~UnitSpriteManager() = default;

    std::vector<float> m_baseDamgeTable;
    std::size_t m_baseDamageTableStride{0};
};

Q_DECLARE_INTERFACE(UnitSpriteManager, "UnitSpriteManager");

#endif // UNITSPRITEMANAGER_H
