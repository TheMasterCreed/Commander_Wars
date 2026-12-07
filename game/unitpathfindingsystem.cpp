#include <QVector4D>

#include "resource_management/movementtablemanager.h"

#include "coreengine/interpreter.h"

#include "game/co.h"
#include "game/gamerules.h"
#include "game/player.h"
#include "game/gamemap.h"
#include "game/unitpathfindingsystem.h"
#include "game/weather.h"

namespace
{
    constexpr std::size_t INITIAL_FAST_COST_CAPACITY = 64;
    constexpr std::uint32_t HANDLE_KEY_SHIFT = 32;
    constexpr std::uint64_t HASH_MIX_SHIFT_1 = 30;
    constexpr std::uint64_t HASH_MIX_SHIFT_2 = 27;
    constexpr std::uint64_t HASH_MIX_SHIFT_3 = 31;
    constexpr std::uint64_t HASH_MIX_MUL_1 = 0xbf58476d1ce4e5b9ULL;
    constexpr std::uint64_t HASH_MIX_MUL_2 = 0x94d049bb133111ebULL;
    constexpr std::uint64_t HASH_COMBINE_SEED = 0x9e3779b97f4a7c15ULL;

    std::uint64_t mixFastCostKey(std::uint64_t key)
    {
        key ^= key >> HASH_MIX_SHIFT_1;
        key *= HASH_MIX_MUL_1;
        key ^= key >> HASH_MIX_SHIFT_2;
        key *= HASH_MIX_MUL_2;
        key ^= key >> HASH_MIX_SHIFT_3;
        return key;
    }

    void mixHashValue(std::uint64_t& hash, std::uint64_t value)
    {
        hash ^= mixFastCostKey(value + HASH_COMBINE_SEED);
        hash *= HASH_MIX_MUL_1;
    }

    std::uint64_t computeCoStateHash(GameMap& map, Unit& unit)
    {
        std::uint64_t hash = HASH_COMBINE_SEED;
        Player* pOwner = unit.getOwner();
        const qint32 playerCount = map.getPlayerCount();
        for (qint32 i = 0; i < playerCount; ++i)
        {
            Player* pPlayer = map.getPlayer(i);
            if (pPlayer != nullptr &&
                (pOwner == nullptr || pPlayer == pOwner || pPlayer->isEnemy(pOwner)))
            {
                const qint32 coCount = pPlayer->getMaxCoCount();
                mixHashValue(hash, static_cast<std::uint64_t>(i));
                mixHashValue(hash, static_cast<std::uint64_t>(coCount));
                for (qint32 coIdx = 0; coIdx < coCount; ++coIdx)
                {
                    CO* pCO = pPlayer->getCO(coIdx);
                    mixHashValue(hash, static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(pCO)));
                    if (pCO != nullptr)
                    {
                        mixHashValue(hash, static_cast<std::uint64_t>(pCO->getPowerMode()));
                        mixHashValue(hash, pCO->getPerkRevision());
                    }
                }
            }
        }
        return hash;
    }

    bool hasActiveMovementModifier(Interpreter* pInterpreter, GameMap& map, Unit& unit)
    {
        JsCallbackRegistry& registry = pInterpreter->callbackRegistry();
        if (registry.anyTerrainHasCallback(JsCallbackId::GetMovementcostModifier))
        {
            return true;
        }
        Weather* pWeather = map.getGameRules()->getCurrentWeather();
        if (pWeather != nullptr && pWeather->hasMovementCostModifier())
        {
            return true;
        }
        Player* pOwner = unit.getOwner();
        const qint32 playerCount = map.getPlayerCount();
        for (qint32 i = 0; i < playerCount; ++i)
        {
            Player* pPlayer = map.getPlayer(i);
            if (pPlayer != nullptr &&
                (pOwner == nullptr || pPlayer == pOwner || pPlayer->isEnemy(pOwner)))
            {
                const qint32 coCount = pPlayer->getMaxCoCount();
                for (qint32 coIdx = 0; coIdx < coCount; ++coIdx)
                {
                    CO* pCO = pPlayer->getCO(coIdx);
                    if (pCO != nullptr &&
                        pCO->hasActivePerkCallback(pInterpreter, JsCallbackId::GetMovementcostModifier))
                    {
                        return true;
                    }
                }
            }
        }
        return false;
    }
}

UnitPathFindingSystem::UnitPathFindingSystem(GameMap* pMap, Unit* pUnit, Player* pPlayer)
    : PathFindingSystem(pUnit->Unit::getX(), pUnit->Unit::getY(),
                        pMap->getMapWidth(),
                        pMap->getMapHeight()),
      m_pUnit(pUnit),
      m_pPlayer(pPlayer),
      m_unitMovepoints{m_pUnit->getMovementpoints(QPoint(pUnit->Unit::getX(), pUnit->Unit::getY()))},
      m_pMap(pMap)
{
#ifdef GRAPHICSUPPORT
    setObjectName("UnitPathFindingSystem");
#endif
    Interpreter::setCppOwnerShip(this);
    if (m_pPlayer == nullptr)
    {
        m_pPlayer = m_pUnit->getOwner();
    }
    setMovepoints(m_unitMovepoints);
}

void UnitPathFindingSystem::onBeforeExplore()
{
    m_inExplore = true;
    if (m_fast)
    {
        refreshFastGuardIfNeeded(Interpreter::getInstance(), true);
    }
}

void UnitPathFindingSystem::onAfterExplore()
{
    m_inExplore = false;
}

void UnitPathFindingSystem::refreshFastGuardIfNeeded(Interpreter* pInterpreter, bool fullCheck)
{
    if (m_pMap == nullptr || m_pUnit == nullptr || pInterpreter == nullptr)
    {
        m_supportsShortCuts = false;
        m_fastGuardAllowsCache = false;
        return;
    }
    JsCallbackRegistry& registry = pInterpreter->callbackRegistry();
    const std::uint64_t currentEpoch = registry.epoch();
    GameRules* pRules = m_pMap->getGameRules();
    Weather* pCurrentWeather = pRules->getCurrentWeather();
    if (!fullCheck)
    {
        if (m_fastGuardEpoch == currentEpoch && m_cachedWeather == pCurrentWeather)
        {
            return;
        }
    }
    else
    {
        const QString movementType = m_pUnit->getMovementType();
        const bool d2dEnabled = pRules->getEnableDayToDayCoAbilities();
        const std::uint64_t coStateHash = computeCoStateHash(*m_pMap, *m_pUnit);
        if (m_fastGuardEpoch == currentEpoch &&
            m_cachedWeather == pCurrentWeather &&
            m_cachedMovementType == movementType &&
            m_cachedD2dEnabled == d2dEnabled &&
            m_cachedCoStateHash == coStateHash)
        {
            return;
        }
    }

    m_fastCostTable.clear();
    m_fastCostCount = 0;
    const QString movementType = m_pUnit->getMovementType();
    m_supportsShortCuts = MovementTableManager::getInstance()->getSupportsFastPfs(movementType);
    m_fastGuardAllowsCache = m_supportsShortCuts && !hasActiveMovementModifier(pInterpreter, *m_pMap, *m_pUnit);
    // Capture epoch and state after JS evaluation so a mutating getSupportsFastPfs never pins stale state.
    m_fastGuardEpoch = registry.epoch();
    m_cachedWeather = pRules->getCurrentWeather();
    m_cachedMovementType = m_pUnit->getMovementType();
    m_cachedD2dEnabled = pRules->getEnableDayToDayCoAbilities();
    m_cachedCoStateHash = computeCoStateHash(*m_pMap, *m_pUnit);
}

bool UnitPathFindingSystem::tryLookupFastCost(std::uint64_t key, qint32& outCost) const
{
    if (m_fastCostTable.empty())
    {
        return false;
    }
    const std::size_t mask = m_fastCostTable.size() - 1;
    std::size_t slot = static_cast<std::size_t>(mixFastCostKey(key)) & mask;
    while (m_fastCostTable[slot].occupied)
    {
        if (m_fastCostTable[slot].key == key)
        {
            outCost = m_fastCostTable[slot].cost;
            return true;
        }
        slot = (slot + 1) & mask;
    }
    return false;
}

void UnitPathFindingSystem::rehashFastCostTable(std::size_t newCapacity)
{
    std::vector<FastCostEntry> nextTable(newCapacity);
    const std::size_t mask = newCapacity - 1;
    for (const FastCostEntry& entry : m_fastCostTable)
    {
        if (entry.occupied)
        {
            std::size_t slot = static_cast<std::size_t>(mixFastCostKey(entry.key)) & mask;
            while (nextTable[slot].occupied)
            {
                slot = (slot + 1) & mask;
            }
            nextTable[slot] = entry;
        }
    }
    m_fastCostTable = std::move(nextTable);
}

void UnitPathFindingSystem::insertFastCost(std::uint64_t key, qint32 cost)
{
    if (m_fastCostTable.empty())
    {
        m_fastCostTable.resize(INITIAL_FAST_COST_CAPACITY);
    }
    else if ((m_fastCostCount + 1) * 2 > m_fastCostTable.size())
    {
        rehashFastCostTable(m_fastCostTable.size() * 2);
    }
    const std::size_t mask = m_fastCostTable.size() - 1;
    std::size_t slot = static_cast<std::size_t>(mixFastCostKey(key)) & mask;
    while (m_fastCostTable[slot].occupied)
    {
        if (m_fastCostTable[slot].key == key)
        {
            m_fastCostTable[slot].cost = cost;
            return;
        }
        slot = (slot + 1) & mask;
    }
    m_fastCostTable[slot] = FastCostEntry{key, cost, true};
    ++m_fastCostCount;
}

qint32 UnitPathFindingSystem::getRemainingCost(qint32 x, qint32 y, qint32 currentCost)
{
    if (m_Movepoints > 0)
    {
        return m_Movepoints - currentCost;
    }
    else if (m_Movepoints == -2)
    {
        return 1;
    }
    else
    {
        return -1;
    }
}

bool UnitPathFindingSystem::finished(qint32, qint32, qint32)
{
    return false;
}

qint32 UnitPathFindingSystem::getCosts(qint32 index, qint32 x, qint32 y, qint32 curX, qint32 curY, qint32 currentCost)
{
    qint32 direction = getMoveDirection(curX, curY, x, y);
    if (direction == Directions::Unknown)
    {
        return m_pUnit->getMovementCosts(x, y, x, y);
    }
    else if (m_movecosts[index][direction] == infinite)
    {
        
        if (m_pMap != nullptr && m_pMap->onMap(x, y))
        {
            Terrain* pTerrain = m_pMap->getTerrain(x, y);
            Unit* pUnit = pTerrain->getUnit();
            if (!m_useBasecosts)
            {
                // check for an enemy on the field
                if (pUnit != nullptr &&
                    pUnit->getHp() > 0.0)
                {
                    // ignore unit if it's not an enemy unit or if it's stealthed
                    if (m_pUnit->getOwner()->isEnemyUnit(pUnit) &&
                        (!pUnit->isStealthed(m_pPlayer)))
                    {
                        if (!m_pUnit->getIgnoreUnitCollision() &&
                            !m_ignoredEnemyUnitIds.contains(pUnit->getUniqueID()) &&
                            (m_ignoreEnemies == CollisionIgnore::Off ||
                             (m_ignoreEnemies == CollisionIgnore::OnlyNotMovedEnemies && !pUnit->getHasMoved())))
                        {
                            m_movecosts[index][direction] = -1;
                            return m_movecosts[index][direction];
                        }
                    }
                }
            }
            if (m_fast)
            {
                Interpreter* pInterpreter = Interpreter::getInstance();
                refreshFastGuardIfNeeded(pInterpreter, !m_inExplore);
                if (m_fastGuardAllowsCache && m_pMap->onMap(curX, curY))
                {
                    Terrain* pCurTerrain = m_pMap->getTerrain(curX, curY);
                    // Require unoccupied bare single-layer terrains on both tiles so buildings, base overlays, and unit-aware movement mods stay exact.
                    if (pUnit == nullptr &&
                        pCurTerrain->getUnit() == nullptr &&
                        pCurTerrain->getBuilding() == nullptr &&
                        pTerrain->getBuilding() == nullptr &&
                        pCurTerrain->getNextBaseTerrain() == nullptr &&
                        pTerrain->getNextBaseTerrain() == nullptr)
                    {
                        JsCallbackRegistry& registry = pInterpreter->callbackRegistry();
                        const std::uint32_t fromHandle = pCurTerrain->resolveJsHandle(registry);
                        const std::uint32_t toHandle = pTerrain->resolveJsHandle(registry);
                        if (fromHandle != JsObjectRef::INVALID_HANDLE &&
                            toHandle != JsObjectRef::INVALID_HANDLE)
                        {
                            const std::uint64_t key = (static_cast<std::uint64_t>(fromHandle) << HANDLE_KEY_SHIFT) |
                                                      static_cast<std::uint64_t>(toHandle);
                            qint32 cachedCost = 0;
                            if (tryLookupFastCost(key, cachedCost))
                            {
                                m_movecosts[index][direction] = cachedCost;
                                return cachedCost;
                            }
                            const qint32 cost = m_pUnit->getMovementCosts(x, y, curX, curY);
                            if (registry.epoch() == m_fastGuardEpoch &&
                                m_pMap->getGameRules()->getCurrentWeather() == m_cachedWeather)
                            {
                                insertFastCost(key, cost);
                            }
                            m_movecosts[index][direction] = cost;
                            return cost;
                        }
                    }
                }
            }
            m_movecosts[index][direction] = m_pUnit->getMovementCosts(x, y, curX, curY);
            return m_movecosts[index][direction];
        }
        else
        {
            m_movecosts[index][direction] = -1;
            return -1;
        }
    }
    return m_movecosts[index][direction];
}

qint32 UnitPathFindingSystem::getCosts(const std::vector<QPoint> & path)
{
    qint32 totalCosts = 0;
    for (qint32 i = path.size() - 2; i >= 0; i--)
    {
        totalCosts += UnitPathFindingSystem::getCosts(getIndex(path[i].x(), path[i].y()), path[i].x(), path[i].y(),
                                                      path[i + 1].x(), path[i + 1].y(), totalCosts);
    }
    return totalCosts;
}

qint32 UnitPathFindingSystem::getCosts(const QVector<QPoint> path)
{
    qint32 totalCosts = 0;
    for (qint32 i = path.size() - 2; i >= 0; i--)
    {
        totalCosts += UnitPathFindingSystem::getCosts(getIndex(path[i].x(), path[i].y()), path[i].x(), path[i].y(),
                                                      path[i + 1].x(), path[i + 1].y(), totalCosts);
    }
    return totalCosts;
}

std::vector<QPoint> UnitPathFindingSystem::getClosestReachableMovePath(QPoint target, qint32 movepoints, bool direct)
{    
    if (m_pMap != nullptr)
    {
        std::vector<QVector4D> usedNodes;
        std::vector<QVector4D> nextNodes;
        std::vector<QVector4D> currentNodes;
        currentNodes.push_back(QVector4D(target.x(), target.y(), target.x(), target.y()));
        while (currentNodes.size() > 0 || nextNodes.size() > 0)
        {
            if (currentNodes.size() == 0)
            {
                // swap nodes
                currentNodes.insert(currentNodes.end(), nextNodes.begin(), nextNodes.end());
                nextNodes.clear();
            }
            QVector4D currentNode = currentNodes.front();
            currentNodes.erase(currentNodes.cbegin());
            usedNodes.push_back(currentNode);
            qint32 currentCost = getTargetCosts(currentNode.x(), currentNode.y());
            Unit* pNodeUnit = m_pMap->getTerrain(currentNode.x(), currentNode.y())->getUnit();
            // empty field or unit ignores collision and can move on the field
            // or we are on this field
            if (isCrossable(pNodeUnit, currentNode.x(), currentNode.y(), currentNode.z(), currentNode.w(),
                            getTargetCosts(currentNode.x(), currentNode.y()), movepoints))
            {

                return getPathFast(currentNode.x(), currentNode.y());
            }
            else
            {
                // check surrounding nodes
                for (qint32 i = 0; i < 4; i++)
                {
                    QVector4D test;
                    switch (i)
                    {
                        case 0:
                        {
                            test = QVector4D(currentNode.x() + 1, currentNode.y(),
                                             currentNode.x(), currentNode.y());
                            break;
                        }
                        case 1:
                        {
                            test = QVector4D(currentNode.x() - 1, currentNode.y(),
                                             currentNode.x(), currentNode.y());
                            break;
                        }
                        case 2:
                        {
                            test = QVector4D(currentNode.x(), currentNode.y() + 1,
                                             currentNode.x(), currentNode.y());
                            break;
                        }
                        default:
                        {
                            test = QVector4D(currentNode.x(), currentNode.y() - 1,
                                             currentNode.x(), currentNode.y());
                            break;
                        }
                    }
                    qint32 testCost = getTargetCosts(test.x(), test.y());
                    // add next node if it's more expensive and not added
                    if (!direct &&
                        testCost > currentCost &&
                        !GlobalUtils::contains(usedNodes, test) &&
                        !GlobalUtils::contains(nextNodes, test))
                    {
                        nextNodes.push_back(test);
                    }
                    // add previous nodes if it's a previous one and not used yet
                    else if (testCost >= 0 &&
                             testCost <= currentCost &&
                             !GlobalUtils::contains(usedNodes, test) &&
                             !GlobalUtils::contains(nextNodes, test))
                    {
                        nextNodes.push_back(test);
                    }
                }
            }
        }
    }
    return std::vector<QPoint>();
}

std::vector<QPoint> UnitPathFindingSystem::getClosestReachableMovePath(std::vector<QPoint>& path, qint32 movepoints)
{
    if (movepoints > 0 && path.size() > 0)
    {
        std::vector<QPoint> ret;
        std::vector<QPoint> buffer;
        qint32 currentCosts = 0;
        
        QPoint lastValidPoint = path[path.size() - 1];
        ret.push_back(lastValidPoint);
        if (m_pMap != nullptr)
        {
            for (qint32 i = path.size() - 2; i >= 0; i--)
            {

                Unit* pNodeUnit = m_pMap->getTerrain(path[i].x(), path[i].y())->getUnit();
                currentCosts += getCosts(getIndex(path[i].x(), path[i].y()), path[i].x(), path[i].y(),
                                         path[i + 1].x(), path[i + 1].y(), currentCosts);
                if (isCrossable(pNodeUnit, path[i].x(), path[i].y(), path[i + 1].x(), path[i + 1].y(), currentCosts, movepoints))
                {
                    lastValidPoint = path[i];
                    for (qint32 i2 = 0; i2 < buffer.size(); i2++)
                    {
                        ret.insert(ret.cbegin(), buffer[i2]);
                    }
                    ret.insert(ret.cbegin(), lastValidPoint);
                    buffer.clear();
                }
                else if (currentCosts > movepoints ||
                         blockedByEnemy(pNodeUnit))
                {
                    break;
                }
                else
                {
                    buffer.push_back(path[i]);
                }
            }
        }
        return ret;
    }
    else if (movepoints == 0 && path.size() > 0)
    {
        return std::vector<QPoint>(1, path[path.size() - 1]);
    }
    else
    {
        return path;
    }
}

std::vector<QPoint> UnitPathFindingSystem::getClosestReachableMovePath(QVector<QPoint> & path, qint32 movepoints)
{
    std::vector<QPoint> stdPath;
    stdPath.reserve(path.size());
    for (auto & point : path)
    {
        stdPath.push_back(point);
    }
    return getClosestReachableMovePath(stdPath, movepoints);
}

QVector<QPoint> UnitPathFindingSystem::getJsClosestReachableMovePath(QVector<QPoint> path, qint32 movepoints)
{
    auto stdPath = getClosestReachableMovePath(path, movepoints);
    QVector<QPoint> outPath;
    outPath.reserve(path.size());
    for (auto & point : stdPath)
    {
        outPath.push_back(point);
    }
    return outPath;
}

bool UnitPathFindingSystem::isCrossable(Unit* pNodeUnit, qint32 x, qint32 y, qint32 curX, qint32 curY, qint32 movementCosts, qint32 movepoints)
{
    if ((pNodeUnit == nullptr || // empty field
         (pNodeUnit == m_pUnit) || // current field
         blockedByEnemy(pNodeUnit)) &&
        (movepoints < 0 || movementCosts <= movepoints) && // inside given cost limits
        (getCosts(getIndex(x, y), x, y, curX, curY, 0) > 0))
    {
        return true;
    }
    return false;
}

bool UnitPathFindingSystem::blockedByEnemy(Unit* pNodeUnit)
{
    if ((m_pUnit->getIgnoreUnitCollision() && pNodeUnit != nullptr && m_pUnit->getOwner()->isEnemyUnit(pNodeUnit)) || // oozium move
        (pNodeUnit != nullptr && !pNodeUnit->isStealthed(m_pPlayer) && m_pUnit->getOwner()->isEnemyUnit(pNodeUnit)))
    {
        return true;
    }
    return false;
}

bool UnitPathFindingSystem::getFast() const
{
    return m_fast;
}

void UnitPathFindingSystem::setFast(bool fast)
{
    m_fast = fast;
    if (m_fast)
    {
        refreshFastGuardIfNeeded(Interpreter::getInstance(), true);
    }
}

UnitPathFindingSystem::CollisionIgnore UnitPathFindingSystem::getIgnoreEnemies() const
{
    return m_ignoreEnemies;
}

void UnitPathFindingSystem::setIgnoreEnemies(CollisionIgnore ignoreEnemies)
{
    m_ignoreEnemies = ignoreEnemies;
}

void UnitPathFindingSystem::setIgnoredEnemyUnits(const QSet<qint32> & unitIds)
{
    m_ignoredEnemyUnitIds = unitIds;
}

void UnitPathFindingSystem::setMovepoints(const qint32 &movepoints)
{
    m_Movepoints = movepoints;
    if (m_Movepoints > 0)
    {
        qint32 fuel = m_pUnit->getFuel();
        if (fuel >= 0)
        {
            qint32 fuelCosts = m_pUnit->getMovementFuelCostModifier(m_Movepoints) + m_Movepoints;
            while (fuelCosts > fuel && m_Movepoints > 0)
            {
                m_Movepoints--;
                fuelCosts = m_pUnit->getMovementFuelCostModifier(m_Movepoints) + m_Movepoints;
            }
        }
    }
}

bool UnitPathFindingSystem::getUseBasecosts() const
{
    return m_useBasecosts;
}

void UnitPathFindingSystem::setUseBasecosts(bool useBasecosts)
{
    m_useBasecosts = useBasecosts;
}
