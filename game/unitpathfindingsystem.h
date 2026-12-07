#ifndef UNITPATHFINDINGSYSTEM_H
#define UNITPATHFINDINGSYSTEM_H

#include <cstddef>
#include <cstdint>
#include <vector>

#include <QSet>
#include "coreengine/pathfindingsystem.h"

#include "game/unit.h"

class Interpreter;
class Weather;
class UnitPathFindingSystem;
using spUnitPathFindingSystem = std::shared_ptr<UnitPathFindingSystem>;

class UnitPathFindingSystem : public PathFindingSystem
{
    Q_OBJECT
public:
    enum class CollisionIgnore
    {
        Off,
        OnlyNotMovedEnemies,
        All,
    };

    explicit UnitPathFindingSystem(GameMap* pMap, Unit* pUnit, Player* pPlayer = nullptr);
    virtual ~UnitPathFindingSystem() = default;

    virtual qint32 getRemainingCost(qint32 x, qint32 y, qint32 currentCost) override;
    virtual bool finished(qint32 x, qint32 y, qint32) override;
    virtual qint32 getCosts(qint32 index, qint32 x, qint32 y, qint32 curX, qint32 curY, qint32 currentCost) override;
    qint32 getCosts(const std::vector<QPoint> & path);
    std::vector<QPoint> getClosestReachableMovePath(QPoint target, qint32 movepoints = -2, bool direct = false);
    std::vector<QPoint> getClosestReachableMovePath(std::vector<QPoint>& path, qint32 movepoints);
    std::vector<QPoint> getClosestReachableMovePath(QVector<QPoint>& path, qint32 movepoints);
    void setMovepoints(const qint32 &movepoints);
    bool isCrossable(Unit* pNodeUnit, qint32 x, qint32 y, qint32 curX, qint32 curY, qint32 movementCosts, qint32 movepoints);
    bool blockedByEnemy(Unit* pNodeUnit);
    bool getFast() const;
    void setFast(bool fast);
    CollisionIgnore getIgnoreEnemies() const;
    void setIgnoreEnemies(CollisionIgnore ignoreEnemies);
    void setIgnoredEnemyUnits(const QSet<qint32> & unitIds);
    bool getUseBasecosts() const;
    void setUseBasecosts(bool useBasecosts);

    Q_INVOKABLE qint32 getCosts(const QVector<QPoint> path);
    Q_INVOKABLE QVector<QPoint> getJsClosestReachableMovePath(QVector<QPoint> path, qint32 movepoints);

protected:
    virtual void onBeforeExplore() override;
    virtual void onAfterExplore() override;

private:
    struct FastCostEntry
    {
        std::uint64_t key{0};
        qint32 cost{0};
        bool occupied{false};
    };

    void refreshFastGuardIfNeeded(Interpreter* pInterpreter, bool fullCheck);
    bool tryLookupFastCost(std::uint64_t key, qint32& outCost) const;
    void insertFastCost(std::uint64_t key, qint32 cost);
    void rehashFastCostTable(std::size_t newCapacity);

protected:
    Unit* m_pUnit;
    Player* m_pPlayer{nullptr};
    qint32 m_Movepoints{-2};
    qint32 m_unitMovepoints{0};
    bool m_fast{false};
    bool m_supportsShortCuts{true};
    bool m_useBasecosts{false};
    CollisionIgnore m_ignoreEnemies{CollisionIgnore::Off};
    QSet<qint32> m_ignoredEnemyUnitIds;
    GameMap* m_pMap{nullptr};

private:
    std::vector<FastCostEntry> m_fastCostTable;
    std::size_t m_fastCostCount{0};
    std::uint64_t m_fastGuardEpoch{0};
    std::uint64_t m_cachedCoStateHash{0};
    Weather* m_cachedWeather{nullptr};
    QString m_cachedMovementType;
    bool m_cachedD2dEnabled{false};
    bool m_fastGuardAllowsCache{false};
    bool m_inExplore{false};
};

#endif // UNITPATHFINDINGSYSTEM_H
