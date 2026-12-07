#ifndef PATHFINDINGSYSTEM_H
#define PATHFINDINGSYSTEM_H

#include <array>
#include <cstdint>
#include <vector>

#include <QtGlobal>
#include <QObject>
#include <QVector>
#include <QPoint>

#include "coreengine/qmlvector.h"

class PathFindingSystem;
using spPathFindingSystem = std::shared_ptr<PathFindingSystem>;

class PathFindingSystem : public QObject
{
    Q_OBJECT
public:
    enum Directions : std::uint8_t
    {
        West,
        East,
        South,
        North,
        Max,
        Unknown
    };
    static const qint32 infinite;

    explicit PathFindingSystem(qint32 startX, qint32 startY,
                               qint32 width, qint32 heigth);
    virtual ~PathFindingSystem() = default;

    void setStartPoint(qint32 startX, qint32 startY);
    virtual qint32 getRemainingCost(qint32 x, qint32 y, qint32 currentCost) = 0;
    virtual bool finished(qint32 x, qint32 y, qint32 costs) = 0;
    virtual qint32 getCosts(qint32 index, qint32 x, qint32 y, qint32 curX, qint32 curY, qint32 currentCost) = 0;
    void explore();
    virtual void setFinishNode(qint32 x, qint32 y);

    std::vector<QPoint> getPathFast(qint32 x, qint32 y) const;
    std::vector<QPoint> getTargetPathFast() const;
    static std::vector<QPoint> getFieldsFast(qint32 startX, qint32 startY, qint32 min, qint32 max);
    std::vector<QPoint> getAllNodePointsFast(qint32 maxRange = infinite);

    Q_INVOKABLE void remove()
    {
    }
    Q_INVOKABLE QPoint getTarget() const;
    Q_INVOKABLE qint32 getTargetCosts(qint32 x, qint32 y) const;
    Q_INVOKABLE bool isReachable(qint32 x, qint32 y) const;
    Q_INVOKABLE QmlVectorPoint* getAllQmlVectorPoints();
    Q_INVOKABLE inline qint32 getIndex(qint32 x, qint32 y) const
    {
        return x + y * m_width;
    }
    Q_INVOKABLE QVector<QPoint> getPath(qint32 x, qint32 y) const;
    Q_INVOKABLE QVector<QPoint> getTargetPath() const;
    Q_INVOKABLE static QVector<QPoint> getFields(qint32 startX, qint32 startY, qint32 min, qint32 max);
    Q_INVOKABLE QVector<QPoint> getAllNodePoints(qint32 maxRange = infinite);
    Q_INVOKABLE bool hasPoints(qint32 startX, qint32 startY) const;

protected:
    virtual void onBeforeExplore();
    virtual void onAfterExplore();

    inline qint32 getMoveDirection(const qint32& curX, const qint32& curY,
                                   const qint32& targetX, const qint32& targetY)
    {
        if (curX > targetX)
        {
            return Directions::West;
        }
        else if (curX < targetX)
        {
            return Directions::East;
        }
        else if (curY < targetY)
        {
            return Directions::South;
        }
        else if (curY > targetY)
        {
            return Directions::North;
        }
        else
        {
            return Directions::Unknown;
        }
    }

private:
    struct ReachedTile
    {
        qint32 x{0};
        qint32 y{0};
        qint32 cost{0};
    };

    void ensureReachedTilesSorted();

protected:
    QPoint m_StartPoint;
    qint32 m_width;
    qint32 m_height;
    std::vector<qint32> m_costs;
    std::vector<Directions> m_DirectionMap;
    std::vector<std::array<qint32, Directions::Max>> m_movecosts;
    qint32 m_FinishNode = -1;
    qint32 m_FinishNodeX = -1;
    qint32 m_FinishNodeY = -1;

private:
    std::vector<ReachedTile> m_reachedTiles;
    bool m_reachedSorted{false};
};

#endif // PATHFINDINGSYSTEM_H
