#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <vector>

#include "coreengine/interpreter.h"
#include "coreengine/pathfindingsystem.h"

const qint32 PathFindingSystem::infinite = std::numeric_limits<qint32>::max();

namespace
{
    constexpr std::size_t HEAP_ARITY = 4;
    constexpr qint32 CARDINAL_NEIGHBORS = 4;

    struct HeapNode
    {
        qint32 x{0};
        qint32 y{0};
        qint32 index{0};
        qint32 totalCost{0};
        qint32 currentCosts{0};
        qint32 distance{0};
        std::uint64_t seqNo{0};
        PathFindingSystem::Directions enterDir{PathFindingSystem::Directions::Unknown};
    };

    bool heapNodeBetter(const HeapNode& lhs, const HeapNode& rhs)
    {
        if (lhs.totalCost != rhs.totalCost)
        {
            return lhs.totalCost < rhs.totalCost;
        }
        if (lhs.currentCosts != rhs.currentCosts)
        {
            return lhs.currentCosts < rhs.currentCosts;
        }
        if (lhs.distance != rhs.distance)
        {
            return lhs.distance < rhs.distance;
        }
        return lhs.seqNo < rhs.seqNo;
    }

    void heapPush(std::vector<HeapNode>& heap, const HeapNode& node)
    {
        std::size_t idx = heap.size();
        heap.push_back(node);
        while (idx > 0)
        {
            const std::size_t parent = (idx - 1) / HEAP_ARITY;
            if (!heapNodeBetter(node, heap[parent]))
            {
                break;
            }
            heap[idx] = heap[parent];
            idx = parent;
        }
        heap[idx] = node;
    }

    HeapNode heapPop(std::vector<HeapNode>& heap)
    {
        const HeapNode top = heap.front();
        const HeapNode last = heap.back();
        heap.pop_back();
        const std::size_t size = heap.size();
        if (size > 0)
        {
            std::size_t idx = 0;
            while (true)
            {
                const std::size_t firstChild = idx * HEAP_ARITY + 1;
                if (firstChild >= size)
                {
                    break;
                }
                std::size_t bestChild = firstChild;
                const std::size_t lastChild = std::min(size, firstChild + HEAP_ARITY);
                for (std::size_t c = firstChild + 1; c < lastChild; ++c)
                {
                    if (heapNodeBetter(heap[c], heap[bestChild]))
                    {
                        bestChild = c;
                    }
                }
                if (!heapNodeBetter(heap[bestChild], last))
                {
                    break;
                }
                heap[idx] = heap[bestChild];
                idx = bestChild;
            }
            heap[idx] = last;
        }
        return top;
    }

    struct PathScratch
    {
        std::vector<HeapNode> openHeap;
        std::vector<std::uint32_t> bestStamp;
        std::vector<qint32> bestTotalCost;
        std::vector<qint32> bestCurrentCost;
        std::uint32_t generation{0};

        void prepare(std::size_t tileCount)
        {
            openHeap.clear();
            if (bestStamp.size() < tileCount)
            {
                bestStamp.assign(tileCount, 0);
                bestTotalCost.resize(tileCount);
                bestCurrentCost.resize(tileCount);
                generation = 1;
            }
            else
            {
                ++generation;
                if (generation == 0)
                {
                    std::fill(bestStamp.begin(), bestStamp.end(), 0);
                    generation = 1;
                }
            }
        }
    };

    // Pooled scratch avoids MinGW libwinpthread TLS teardown crashes while staying re-entrant and thread-safe.
    struct PathScratchPool
    {
        std::mutex mutex;
        std::vector<std::unique_ptr<PathScratch>> freeList;

        std::unique_ptr<PathScratch> acquire()
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!freeList.empty())
            {
                std::unique_ptr<PathScratch> scratch = std::move(freeList.back());
                freeList.pop_back();
                return scratch;
            }
            return std::make_unique<PathScratch>();
        }

        void release(std::unique_ptr<PathScratch> scratch)
        {
            if (scratch == nullptr)
            {
                return;
            }
            std::lock_guard<std::mutex> lock(mutex);
            freeList.push_back(std::move(scratch));
        }
    };

    PathScratchPool& pathScratchPool()
    {
        static PathScratchPool pool;
        return pool;
    }

    class ScopedPathScratch
    {
    public:
        explicit ScopedPathScratch(std::size_t tileCount)
            : m_scratch(pathScratchPool().acquire())
        {
            m_scratch->prepare(tileCount);
        }
        ~ScopedPathScratch()
        {
            pathScratchPool().release(std::move(m_scratch));
        }
        ScopedPathScratch(const ScopedPathScratch&) = delete;
        ScopedPathScratch& operator=(const ScopedPathScratch&) = delete;

        PathScratch& get()
        {
            return *m_scratch;
        }

    private:
        std::unique_ptr<PathScratch> m_scratch;
    };

    std::size_t safeGridTileCount(qint32 width, qint32 height)
    {
        if (width <= 0 || height <= 0)
        {
            return 0;
        }
        return static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    }
}

PathFindingSystem::PathFindingSystem(qint32 startX, qint32 startY,
                                     qint32 width, qint32 heigth)
    : m_StartPoint(startX, startY),
      m_width(width),
      m_height(heigth),
      m_costs(safeGridTileCount(width, heigth), infinite),
      m_DirectionMap(safeGridTileCount(width, heigth), Directions::Unknown),
      m_movecosts(safeGridTileCount(width, heigth),
                  std::array<qint32, Directions::Max>({infinite, infinite, infinite, infinite}))
{
#ifdef GRAPHICSUPPORT
    setObjectName("PathFindingSystem");
#endif
    Interpreter::setCppOwnerShip(this);
}

void PathFindingSystem::setStartPoint(qint32 startX, qint32 startY)
{
    m_StartPoint = QPoint(startX, startY);
}

void PathFindingSystem::setFinishNode(qint32 x, qint32 y)
{
    m_FinishNode = x + y * m_width;
    m_FinishNodeX = x;
    m_FinishNodeY = y;
}

void PathFindingSystem::onBeforeExplore()
{
}

void PathFindingSystem::onAfterExplore()
{
}

void PathFindingSystem::explore()
{
    if (m_StartPoint.x() < 0 || m_StartPoint.y() < 0 ||
        m_StartPoint.x() >= m_width || m_StartPoint.y() >= m_height)
    {
        oxygine::handleErrorPolicy(oxygine::ep_show_error, "PathFindingSystem::explore invalid start point");
        return;
    }

    struct ScopedExploreHooks
    {
        PathFindingSystem& owner;
        explicit ScopedExploreHooks(PathFindingSystem& target)
            : owner(target)
        {
            owner.onBeforeExplore();
        }
        ~ScopedExploreHooks()
        {
            owner.onAfterExplore();
        }
        ScopedExploreHooks(const ScopedExploreHooks&) = delete;
        ScopedExploreHooks& operator=(const ScopedExploreHooks&) = delete;
    };
    ScopedExploreHooks exploreHooks(*this);

    ScopedPathScratch scratchLease(m_costs.size());
    PathScratch& scratch = scratchLease.get();
    auto& openHeap = scratch.openHeap;
    const std::uint32_t gen = scratch.generation;
    std::uint64_t nextSeqNo = 0;

    const qint32 startIndex = getIndex(m_StartPoint.x(), m_StartPoint.y());
    heapPush(openHeap, HeapNode{m_StartPoint.x(), m_StartPoint.y(), startIndex, 0, 0, 0, nextSeqNo++, Directions::Unknown});
    scratch.bestStamp[static_cast<std::size_t>(startIndex)] = gen;
    scratch.bestTotalCost[static_cast<std::size_t>(startIndex)] = 0;
    scratch.bestCurrentCost[static_cast<std::size_t>(startIndex)] = 0;

    while (!openHeap.empty())
    {
        const HeapNode pCurrent = heapPop(openHeap);
        if (pCurrent.index < 0 || m_costs[static_cast<std::size_t>(pCurrent.index)] != infinite)
        {
            if (pCurrent.index < 0)
            {
                oxygine::handleErrorPolicy(oxygine::ep_show_error, "PathFindingSystem::explore unknown search error");
            }
            continue;
        }

        const qint32 currentCost = pCurrent.currentCosts;
        m_costs[static_cast<std::size_t>(pCurrent.index)] = currentCost;
        m_DirectionMap[static_cast<std::size_t>(pCurrent.index)] = pCurrent.enterDir;
        m_reachedTiles.push_back(ReachedTile{pCurrent.x, pCurrent.y, currentCost});
        m_reachedSorted = false;

        if (finished(pCurrent.x, pCurrent.y, pCurrent.totalCost))
        {
            setFinishNode(pCurrent.x, pCurrent.y);
            break;
        }

        for (qint32 i = 0; i < CARDINAL_NEIGHBORS; ++i)
        {
            qint32 neighboursIndex = -1;
            qint32 neighboursX = -1;
            qint32 neighboursY = -1;
            Directions enterDir = Directions::Unknown;
            if (i == 0)
            {
                if (pCurrent.x + 1 >= m_width)
                {
                    continue;
                }
                neighboursIndex = pCurrent.index + 1;
                neighboursX = pCurrent.x + 1;
                neighboursY = pCurrent.y;
                enterDir = Directions::East;
            }
            else if (i == 1)
            {
                if (pCurrent.x <= 0)
                {
                    continue;
                }
                neighboursIndex = pCurrent.index - 1;
                neighboursX = pCurrent.x - 1;
                neighboursY = pCurrent.y;
                enterDir = Directions::West;
            }
            else if (i == 2)
            {
                if (pCurrent.y + 1 >= m_height)
                {
                    continue;
                }
                neighboursIndex = pCurrent.index + m_width;
                neighboursX = pCurrent.x;
                neighboursY = pCurrent.y + 1;
                enterDir = Directions::South;
            }
            else
            {
                if (pCurrent.y <= 0)
                {
                    continue;
                }
                neighboursIndex = pCurrent.index - m_width;
                neighboursX = pCurrent.x;
                neighboursY = pCurrent.y - 1;
                enterDir = Directions::North;
            }

            if (m_costs[static_cast<std::size_t>(neighboursIndex)] != infinite)
            {
                continue;
            }

            const qint32 neighboursCosts = getCosts(neighboursIndex, neighboursX, neighboursY, pCurrent.x, pCurrent.y, currentCost);
            if (neighboursCosts >= 0)
            {
                const qint32 newCosts = neighboursCosts + currentCost;
                const qint32 remainingCosts = getRemainingCost(neighboursX, neighboursY, newCosts);
                if (remainingCosts >= 0)
                {
                    const qint32 totalCost = newCosts + remainingCosts;
                    const std::size_t uIdx = static_cast<std::size_t>(neighboursIndex);
                    // For a fixed tile, distance is constant and seqNo strictly increases, so any equal-or-worse push is dominated.
                    if (scratch.bestStamp[uIdx] == gen)
                    {
                        const qint32 prevTotal = scratch.bestTotalCost[uIdx];
                        if (prevTotal < totalCost ||
                            (prevTotal == totalCost && scratch.bestCurrentCost[uIdx] <= newCosts))
                        {
                            continue;
                        }
                    }
                    scratch.bestStamp[uIdx] = gen;
                    scratch.bestTotalCost[uIdx] = totalCost;
                    scratch.bestCurrentCost[uIdx] = newCosts;
                    const qint32 dist = qAbs(neighboursX - m_StartPoint.x()) + qAbs(neighboursY - m_StartPoint.y());
                    heapPush(openHeap, HeapNode{neighboursX, neighboursY, neighboursIndex, totalCost, newCosts, dist, nextSeqNo++, enterDir});
                }
            }
        }
    }
}

void PathFindingSystem::ensureReachedTilesSorted()
{
    if (!m_reachedSorted)
    {
        std::sort(m_reachedTiles.begin(), m_reachedTiles.end(),
                  [](const ReachedTile& lhs, const ReachedTile& rhs)
                  {
                      return lhs.x != rhs.x ? lhs.x < rhs.x : lhs.y < rhs.y;
                  });
        m_reachedSorted = true;
    }
}

std::vector<QPoint> PathFindingSystem::getFieldsFast(qint32 startX, qint32 startY, qint32 min, qint32 max)
{
    std::vector<QPoint> points;
    for (qint32 x = -max; x <= max; x++)
    {
        for (qint32 y = -max; y <= max; y++)
        {
            if ((qAbs(x) + qAbs(y) >= min) && (qAbs(x) + qAbs(y) <= max))
            {
                points.push_back(QPoint(startX + x, startY + y));
            }
        }
    }
    return points;
}

std::vector<QPoint> PathFindingSystem::getAllNodePointsFast(qint32 maxRange)
{
    ensureReachedTilesSorted();
    std::vector<QPoint> points;
    points.reserve(m_reachedTiles.size());
    for (const ReachedTile& tile : m_reachedTiles)
    {
        if (tile.cost >= 0 && tile.cost < maxRange)
        {
            points.emplace_back(tile.x, tile.y);
        }
    }
    return points;
}

QmlVectorPoint* PathFindingSystem::getAllQmlVectorPoints()
{
    ensureReachedTilesSorted();
    auto* ret = MemoryManagement::createAndTrackJsObject<QmlVectorPoint>();
    for (const ReachedTile& tile : m_reachedTiles)
    {
        if (tile.cost >= 0 && tile.cost < infinite)
        {
            ret->append(QPoint(tile.x, tile.y));
        }
    }
    return ret;
}

std::vector<QPoint> PathFindingSystem::getTargetPathFast() const
{
    if (m_FinishNode >= 0)
    {
        return getPathFast(m_FinishNodeX, m_FinishNodeY);
    }
    return std::vector<QPoint>();
}

QPoint PathFindingSystem::getTarget() const
{
    if (m_FinishNode >= 0)
    {
        return QPoint(m_FinishNodeX, m_FinishNodeY);
    }
    return QPoint(-1, -1);
}

std::vector<QPoint> PathFindingSystem::getPathFast(qint32 x, qint32 y) const
{
    std::vector<QPoint> points;
    qint32 startCost = getTargetCosts(x, y);
    if (startCost >= 0)
    {
        qint32 curX = x;
        qint32 curY = y;
        points.push_back(QPoint(curX, curY));
        while (curX != m_StartPoint.x() ||
               curY != m_StartPoint.y())
        {
            switch (m_DirectionMap[static_cast<std::size_t>(getIndex(curX, curY))])
            {
                case Directions::East:
                {
                    curX -= 1;
                    break;
                }
                case Directions::West:
                {
                    curX += 1;
                    break;
                }
                case Directions::South:
                {
                    curY -= 1;
                    break;
                }
                case Directions::North:
                {
                    curY += 1;
                    break;
                }
                default:
                {
                    return points;
                }
            }
            points.push_back(QPoint(curX, curY));
        }
    }
    return points;
}

qint32 PathFindingSystem::getTargetCosts(qint32 x, qint32 y) const
{
    if (x >= 0 && x < m_width &&
        y >= 0 && y < m_height)
    {
        const qint32 cost = m_costs[static_cast<std::size_t>(getIndex(x, y))];
        if (cost < infinite)
        {
            return cost;
        }
    }
    return -1;
}

bool PathFindingSystem::isReachable(qint32 x, qint32 y) const
{
    return getTargetCosts(x, y) >= 0;
}

QVector<QPoint> PathFindingSystem::getPath(qint32 x, qint32 y) const
{
    auto points = getPathFast(x, y);
    QVector<QPoint> path;
    path.reserve(static_cast<qsizetype>(points.size()));
    for (auto & point : points)
    {
        path.append(point);
    }
    return path;
}

QVector<QPoint> PathFindingSystem::getTargetPath() const
{
    auto points = getTargetPathFast();
    QVector<QPoint> path;
    path.reserve(static_cast<qsizetype>(points.size()));
    for (auto & point : points)
    {
        path.append(point);
    }
    return path;
}

QVector<QPoint> PathFindingSystem::getFields(qint32 startX, qint32 startY, qint32 min, qint32 max)
{
    auto points = getFieldsFast(startX, startY, min, max);
    QVector<QPoint> path;
    path.reserve(static_cast<qsizetype>(points.size()));
    for (auto & point : points)
    {
        path.append(point);
    }
    return path;
}

bool PathFindingSystem::hasPoints(qint32 startX, qint32 startY) const
{
    const qint32 offsets[CARDINAL_NEIGHBORS][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
    for (qint32 i = 0; i < CARDINAL_NEIGHBORS; ++i)
    {
        const qint32 nx = startX + offsets[i][0];
        const qint32 ny = startY + offsets[i][1];
        if (nx >= 0 && nx < m_width && ny >= 0 && ny < m_height)
        {
            const qint32 cost = m_costs[static_cast<std::size_t>(getIndex(nx, ny))];
            if (cost != infinite && cost > 0)
            {
                return true;
            }
        }
    }
    return false;
}

QVector<QPoint> PathFindingSystem::getAllNodePoints(qint32 maxRange)
{
    auto points = getAllNodePointsFast(maxRange);
    QVector<QPoint> path;
    path.reserve(static_cast<qsizetype>(points.size()));
    for (auto & point : points)
    {
        path.append(point);
    }
    return path;
}
