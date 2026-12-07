#include "coreengine/mainapp.h"

#include "game/gamemap.h"
#include "game/terrain.h"
#include "game/unit.h"
#include "game/building.h"
#include "game/player.h"
#include "game/co.h"

#include "ai/coreai.h"

void GameMap::extendMap(const QString mapFile, GameEnums::Directions direction)
{
    QString file = mapFile;
    if (!QFile::exists(file))
    {
        file = oxygine::Resource::RCC_PREFIX_PATH + mapFile;
    }
    if (QFile::exists(file) &&
        (direction == GameEnums::Directions_North ||
         direction == GameEnums::Directions_South ||
         direction == GameEnums::Directions_East ||
         direction == GameEnums::Directions_West))
    {
        Mainapp::getInstance()->pauseRendering();
        {
            spGameMap pMap = MemoryManagement::create<GameMap>(file, true, false, false);
            qint32 endWidth = 0;
            qint32 endHeight = 0;
            qint32 offsetX = 0;
            qint32 offsetY = 0;
            if (direction == GameEnums::Directions_North)
            {
                resizeMap(0, pMap->getMapHeight(), 0, 0);
                endWidth = getMapWidth();
                endHeight = pMap->getMapHeight();
            }
            else if (direction == GameEnums::Directions_South)
            {
                offsetY = getMapHeight();
                resizeMap(0, 0, 0, pMap->getMapHeight());
                endWidth = getMapWidth();
                endHeight = pMap->getMapHeight();
            }
            else if (direction == GameEnums::Directions_East)
            {
                offsetX = getMapWidth();
                resizeMap(0, 0, pMap->getMapWidth(), 0);
                endWidth = pMap->getMapWidth();
                endHeight = getMapHeight();
            }
            else if (direction == GameEnums::Directions_West)
            {
                resizeMap(pMap->getMapWidth(), 0, 0, 0);
                endWidth = pMap->getMapWidth();
                endHeight = getMapHeight();
            }
            // Clear pMap's index before moving terrains so pMap::~GameMap cannot reset transferred entities.
            pMap->m_entityIndex.clear();
            for (qint32 y = 0; y < endHeight; ++y)
            {
                for (qint32 x = 0; x < endWidth; ++x)
                {
                    qint32 targetX = x + offsetX;
                    qint32 targetY = y + offsetY;
                    if (pMap->onMap(x, y))
                    {
                        spTerrain pTerrain = pMap->m_fields[pMap->fieldIndex(x, y)];
                        pMap->setField(x, y, spTerrain());
                        m_fields[fieldIndex(targetX, targetY)]->detachAndRemove();
                        pTerrain->setX(targetX);
                        pTerrain->setY(targetY);
                        setField(targetX, targetY, pTerrain);
                        m_rowSprites[targetY]->addChild(pTerrain);
                        pTerrain->setPosition(targetX * m_imagesize, targetY * m_imagesize);
                        pTerrain->setMapForExtending(this);
                        Unit* pUnit = pTerrain->getUnit();
                        if (pUnit != nullptr)
                        {
                            pUnit->setAiMode(pUnit->getAiMode());
                        }
                    }
                    else
                    {
                        spTerrain pTerrain = Terrain::createTerrain(GameMap::PLAINS, targetX, targetY, "", this);
                        m_rowSprites[y]->addChild(pTerrain);
                        setField(targetX, targetY, pTerrain);
                        m_rowSprites[targetY]->addChild(pTerrain);
                        pTerrain->setPosition(targetX * m_imagesize, targetY * m_imagesize);
                    }
                }
            }
        }
        m_entityIndex.rebuildFromMap(*this);
        updateSprites(-1, -1, true);
        for (qint32 i = 0; i < m_players.size(); ++i)
        {
            m_players[i]->loadVisionFields();
            CoreAI* pAi = dynamic_cast<CoreAI*>(m_players[i]->getBaseGameInput());
            if (pAi != nullptr)
            {
                pAi->resetToTurnStart();
            }
        }
        registerMapAtInterpreter();
        m_gameRules->resetFogSprites();
        m_gameRules->createWeatherSprites();
        m_GameScript->init();
        Mainapp::getInstance()->continueRendering();
    }
}

void GameMap::newMap(qint32 width, qint32 heigth, qint32 playerCount, const QString baseTerrain)
{
    Mainapp::getInstance()->pauseRendering();
    clearMap();

    allocateFields(width, heigth);
    m_rowSprites.reserve(heigth);
    for (qint32 y = 0; y < heigth; y++)
    {
        auto pActor = MemoryManagement::create<oxygine::Actor>();
        pActor->setPriority(static_cast<qint32>(Mainapp::ZOrder::Terrain) + y);
        m_rowSprites.push_back(pActor);
        addChild(pActor);
        for (qint32 x = 0; x < width; x++)
        {
            spTerrain pTerrain = Terrain::createTerrain(baseTerrain, x, y, "", this);
            m_rowSprites[y]->addChild(pTerrain);
            setField(x, y, pTerrain);
            pTerrain->setPosition(x * m_imagesize, y * m_imagesize);
        }
    }
    // add two players to a default map :)
    for (qint32 i = 0; i < playerCount; i++)
    {
        m_players.append(MemoryManagement::create<Player>(this));
        m_players[m_players.size() - 1]->init();
        if (i == 0)
        {
            m_players[i]->setBaseGameInput(BaseGameInputIF::createAi(this, GameEnums::AiTypes::AiTypes_Human));
            m_players[i]->setControlType(GameEnums::AiTypes::AiTypes_Human);
        }
        else
        {
            m_players[i]->setBaseGameInput(BaseGameInputIF::createAi(this, GameEnums::AiTypes::AiTypes_Normal));
            m_players[i]->setControlType(GameEnums::AiTypes::AiTypes_Normal);
        }
    }
    m_entityIndex.rebuildFromMap(*this);
    updateSprites(-1, -1, true);
    centerMap(width / 2, heigth / 2);
    Mainapp::getInstance()->continueRendering();
}

void GameMap::changeMap(qint32 width, qint32 heigth, qint32 playerCount)
{
    Mainapp::getInstance()->pauseRendering();
    qint32 currentHeigth = getMapHeight();
    qint32 currentWidth = getMapWidth();
    qint32 currentPlayerCount = getPlayerCount();

    m_entityIndex.clear();
    std::vector<spTerrain> oldFields = std::move(m_fields);
    for (qint32 y = heigth; y < currentHeigth; ++y)
    {
        if (y < static_cast<qint32>(m_rowSprites.size()))
        {
            m_rowSprites[y]->detachAndRemove();
        }
    }
    if (heigth < static_cast<qint32>(m_rowSprites.size()))
    {
        m_rowSprites.resize(heigth);
    }
    for (qint32 y = static_cast<qint32>(m_rowSprites.size()); y < heigth; ++y)
    {
        auto pActor = MemoryManagement::create<oxygine::Actor>();
        pActor->setPriority(static_cast<qint32>(Mainapp::ZOrder::Terrain) + y);
        m_rowSprites.push_back(pActor);
        addChild(pActor);
    }

    allocateFields(width, heigth);
    for (qint32 y = 0; y < currentHeigth; ++y)
    {
        for (qint32 x = 0; x < currentWidth; ++x)
        {
            spTerrain pOld = oldFields[static_cast<std::size_t>(y) * static_cast<std::size_t>(currentWidth) + static_cast<std::size_t>(x)];
            if (x < width && y < heigth)
            {
                setField(x, y, pOld);
            }
            else if (pOld.get() != nullptr)
            {
                pOld->detachAndRemove();
            }
        }
    }
    for (qint32 y = 0; y < heigth; ++y)
    {
        for (qint32 x = 0; x < width; ++x)
        {
            if (m_fields[fieldIndex(x, y)].get() == nullptr)
            {
                spTerrain pTerrain = Terrain::createTerrain(GameMap::PLAINS, x, y, "", this);
                m_rowSprites[y]->addChild(pTerrain);
                setField(x, y, pTerrain);
                pTerrain->setPosition(x * m_imagesize, y * m_imagesize);
            }
        }
    }

    if (playerCount > currentPlayerCount)
    {
        while (playerCount > m_players.size())
        {
            m_players.append(MemoryManagement::create<Player>(this));
            m_players[m_players.size() - 1]->init();
        }
    }
    else if (playerCount < currentPlayerCount)
    {
        while (playerCount < m_players.size())
        {
            for (qint32 y = 0; y < heigth; y++)
            {
                for (qint32 x = 0; x < width; x++)
                {
                    Terrain* pTerrain = getTerrain(x, y);
                    Building* pBuilding = pTerrain->getBuilding();
                    if (pBuilding != nullptr &&
                        pBuilding->getOwner() == m_players.last().get())
                    {
                        pBuilding->setOwner(nullptr);
                    }
                    Unit* pUnit = pTerrain->getUnit();
                    if (pUnit != nullptr &&
                        pUnit->getOwner() == m_players.last().get())
                    {
                        pTerrain->setUnit(spUnit());
                    }
                }
            }

            m_players.removeLast();
        }
    }
    m_entityIndex.rebuildFromMap(*this);
    updateSprites(-1, -1, true);
    centerMap(width / 2, heigth / 2);
    Mainapp::getInstance()->continueRendering();
}

void GameMap::resizeMap(qint32 left, qint32 top, qint32 right, qint32 bottom)
{
    Mainapp::getInstance()->pauseRendering();
    const qint32 oldWidth = getMapWidth();
    const qint32 oldHeight = getMapHeight();
    const qint32 xOffset = (left + oldWidth > 0) ? left : 0;
    const qint32 afterLeftWidth = oldWidth + xOffset;
    const qint32 newWidth = (right + afterLeftWidth > 0) ? (afterLeftWidth + right) : afterLeftWidth;
    const qint32 yOffset = (top + oldHeight > 0) ? top : 0;
    const qint32 afterTopHeight = oldHeight + yOffset;
    const qint32 newHeight = (bottom + afterTopHeight > 0) ? (afterTopHeight + bottom) : afterTopHeight;

    m_entityIndex.clear();
    std::vector<spTerrain> oldFields = std::move(m_fields);
    for (auto & pRow : m_rowSprites)
    {
        pRow->detachAndRemove();
    }
    m_rowSprites.clear();
    m_rowSprites.reserve(newHeight);
    for (qint32 y = 0; y < newHeight; ++y)
    {
        auto pActor = MemoryManagement::create<oxygine::Actor>();
        pActor->setPriority(static_cast<qint32>(Mainapp::ZOrder::Terrain) + y);
        m_rowSprites.push_back(pActor);
        addChild(pActor);
    }

    allocateFields(newWidth, newHeight);
    for (qint32 oy = 0; oy < oldHeight; ++oy)
    {
        for (qint32 ox = 0; ox < oldWidth; ++ox)
        {
            spTerrain pOld = oldFields[static_cast<std::size_t>(oy) * static_cast<std::size_t>(oldWidth) + static_cast<std::size_t>(ox)];
            const qint32 nx = ox + xOffset;
            const qint32 ny = oy + yOffset;
            if (nx >= 0 && nx < newWidth && ny >= 0 && ny < newHeight)
            {
                if (pOld.get() != nullptr)
                {
                    pOld->detach();
                    m_rowSprites[ny]->addChild(pOld);
                }
                setField(nx, ny, pOld);
            }
            else if (pOld.get() != nullptr)
            {
                pOld->detachAndRemove();
            }
        }
    }
    for (qint32 y = 0; y < newHeight; ++y)
    {
        for (qint32 x = 0; x < newWidth; ++x)
        {
            if (m_fields[fieldIndex(x, y)].get() == nullptr)
            {
                spTerrain pTerrain = Terrain::createTerrain(GameMap::PLAINS, -1, -1, "", this);
                m_rowSprites[y]->addChild(pTerrain);
                setField(x, y, pTerrain);
            }
        }
    }

    qint32 currentWidth = getMapWidth();
    qint32 currentHeigth = getMapHeight();
    for (qint32 y = 0; y < currentHeigth; y++)
    {
        m_rowSprites[y]->setPriority(static_cast<qint32>(Mainapp::ZOrder::Terrain) + y);
        for (qint32 x = 0; x < currentWidth; x++)
        {
            spTerrain pTerrain = m_fields[fieldIndex(x, y)];
            spUnit pUnit = pTerrain->getSpUnit();
            pTerrain->setPosition(x * m_imagesize, y * m_imagesize);
            pTerrain->setX(x);
            pTerrain->setY(y);
            pTerrain->setPriority(pTerrain->getMapTerrainDrawPriority());
            pTerrain->setUnit(pUnit);
        }
    }
    for (qint32 y = 0; y < currentHeigth; y++)
    {
        for (qint32 x = 0; x < currentWidth; x++)
        {
            spBuilding pBuilding = m_fields[fieldIndex(x, y)]->getSpBuilding();
            if (pBuilding.get() != nullptr)
            {
                qint32 buildX = pBuilding->Building::getX();
                qint32 buildY = pBuilding->Building::getY();
                if (buildX - pBuilding->getBuildingWidth() + 1 < 0 ||
                    buildY - pBuilding->getBuildingHeigth() + 1 < 0)
                {
                    m_fields[fieldIndex(x, y)]->setBuilding(spBuilding());
                }
                else
                {
                    m_fields[fieldIndex(buildX, buildY)]->setBuilding(pBuilding);
                }
            }
        }
    }
    m_entityIndex.rebuildFromMap(*this);
    updateSprites(-1, -1, true);
    centerMap(currentWidth / 2, currentHeigth / 2);
    Mainapp::getInstance()->continueRendering();
}

void GameMap::flipX()
{
    Mainapp::getInstance()->pauseRendering();
    m_entityIndex.clear();
    qint32 currentHeigth = getMapHeight();
    qint32 currentWidth = getMapWidth();
    for (qint32 y = 0; y < currentHeigth; y++)
    {
        for (qint32 x = currentWidth / 2; x < currentWidth; x++)
        {
            spTerrain currentTerrain = m_fields[fieldIndex(x, y)];
            currentTerrain->detachAndRemove();
            spTerrain flipTerrain = m_fields[fieldIndex(currentWidth - x - 1, y)];
            spTerrain pTerrain = Terrain::createTerrain(flipTerrain->getTerrainID(), x, y, flipTerrain->getBaseTerrainID(), this);
            m_rowSprites[y]->addChild(pTerrain);
            setField(x, y, pTerrain);
            pTerrain->setPosition(x * m_imagesize, y * m_imagesize);

            spBuilding pCurrentBuilding = flipTerrain->getSpBuilding();
            if (flipTerrain->getBuilding() != nullptr)
            {
                spBuilding pBuilding = MemoryManagement::create<Building>(pCurrentBuilding->getBuildingID(), this);
                pBuilding->setOwner(pCurrentBuilding->getOwner());
                pTerrain->setBuilding(pBuilding);
            }

            spUnit pCurrentUnit = flipTerrain->getSpUnit();
            if (pCurrentUnit.get() != nullptr)
            {
                spUnit pUnit = MemoryManagement::create<Unit>(pCurrentUnit->getUnitID(), pCurrentUnit->getOwner(), false, this);
                pTerrain->setUnit(pUnit);
                pUnit->setAiMode(pCurrentUnit->getAiMode());
            }
        }
    }
    m_entityIndex.rebuildFromMap(*this);
    updateSprites(-1, -1, true);
    centerMap(getMapWidth() / 2, getMapHeight() / 2);
    Mainapp::getInstance()->continueRendering();
}

void GameMap::rotateX()
{
    Mainapp::getInstance()->pauseRendering();
    m_entityIndex.clear();
    qint32 currentHeigth = getMapHeight();
    qint32 currentWidth = getMapWidth();
    for (qint32 y = 0; y < currentHeigth; y++)
    {
        for (qint32 x = currentWidth / 2; x < currentWidth; x++)
        {
            spTerrain currentTerrain = m_fields[fieldIndex(x, y)];
            currentTerrain->detachAndRemove();
            spTerrain flipTerrain = m_fields[fieldIndex(currentWidth - x - 1, currentHeigth - y - 1)];
            spTerrain pTerrain = Terrain::createTerrain(flipTerrain->getTerrainID(), x, y, flipTerrain->getBaseTerrainID(), this);
            m_rowSprites[y]->addChild(pTerrain);
            setField(x, y, pTerrain);
            pTerrain->setPosition(x * m_imagesize, y * m_imagesize);

            spBuilding pCurrentBuilding = flipTerrain->getSpBuilding();
            if (flipTerrain->getBuilding() != nullptr)
            {
                spBuilding pBuilding = MemoryManagement::create<Building>(pCurrentBuilding->getBuildingID(), this);
                pBuilding->setOwner(pCurrentBuilding->getOwner());
                pTerrain->setBuilding(pBuilding);
            }

            spUnit pCurrentUnit = flipTerrain->getSpUnit();
            if (pCurrentUnit.get() != nullptr)
            {
                spUnit pUnit = MemoryManagement::create<Unit>(pCurrentUnit->getUnitID(), pCurrentUnit->getOwner(), false, this);
                pTerrain->setUnit(pUnit);
                pUnit->setAiMode(pCurrentUnit->getAiMode());
            }
        }
    }
    m_entityIndex.rebuildFromMap(*this);
    updateSprites(-1, -1, true);
    centerMap(getMapWidth() / 2, getMapHeight() / 2);
    Mainapp::getInstance()->continueRendering();
}

void GameMap::rotateX90()
{
    Mainapp::getInstance()->pauseRendering();
    m_entityIndex.clear();
    qint32 currentHeigth = getMapHeight();
    qint32 currentWidth = getMapWidth();
    // upper left quarter gets rotated to upper right
    for (qint32 y = 0; y < currentHeigth / 2; y++)
    {
        for (qint32 x = 0; x < currentWidth / 2; x++)
        {
            spTerrain sourceTerrain = m_fields[fieldIndex(x, y)];
            qint32 targetX = currentWidth - x - 1;
            qint32 targetY = currentHeigth / 2 - y - 1;
            spTerrain targetTerrain = m_fields[fieldIndex(targetX, targetY)];
            targetTerrain->detachAndRemove();
            targetTerrain = Terrain::createTerrain(sourceTerrain->getTerrainID(), targetX, targetY, sourceTerrain->getBaseTerrainID(), this);
            m_rowSprites[targetY]->addChild(targetTerrain);
            setField(targetX, targetY, targetTerrain);
            targetTerrain->setPosition(targetX * m_imagesize, targetY * m_imagesize);

            spBuilding pCurrentBuilding = sourceTerrain->getSpBuilding();
            if (sourceTerrain->getBuilding() != nullptr)
            {
                spBuilding pBuilding = MemoryManagement::create<Building>(pCurrentBuilding->getBuildingID(), this);
                pBuilding->setOwner(pCurrentBuilding->getOwner());
                targetTerrain->setBuilding(pBuilding);
            }

            spUnit pCurrentUnit = sourceTerrain->getSpUnit();
            if (pCurrentUnit.get() != nullptr)
            {
                spUnit pUnit = MemoryManagement::create<Unit>(pCurrentUnit->getUnitID(), pCurrentUnit->getOwner(), false, this);
                targetTerrain->setUnit(pUnit);
                pUnit->setAiMode(pCurrentUnit->getAiMode());
            }
        }
    }
    // lower right quarter gets rotated to lower left
    qint32 startY = GlobalUtils::roundUp(static_cast<float>(currentHeigth) / 2.0f);
    qint32 startX = GlobalUtils::roundUp(static_cast<float>(currentWidth) / 2.0f);
    for (qint32 y = startY; y < currentHeigth; y++)
    {
        for (qint32 x = startX; x < currentWidth; x++)
        {
            spTerrain sourceTerrain = m_fields[fieldIndex(x, y)];
            qint32 targetX = currentWidth - x - 1;
            qint32 targetY = currentHeigth - 1 - (y - startY);
            spTerrain targetTerrain = m_fields[fieldIndex(targetX, targetY)];
            targetTerrain->detachAndRemove();
            targetTerrain = Terrain::createTerrain(sourceTerrain->getTerrainID(), targetX, targetY, sourceTerrain->getBaseTerrainID(), this);
            m_rowSprites[targetY]->addChild(targetTerrain);
            setField(targetX, targetY, targetTerrain);
            targetTerrain->setPosition(targetX * m_imagesize, targetY * m_imagesize);

            spBuilding pCurrentBuilding = sourceTerrain->getSpBuilding();
            if (sourceTerrain->getBuilding() != nullptr)
            {
                spBuilding pBuilding = MemoryManagement::create<Building>(pCurrentBuilding->getBuildingID(), this);
                pBuilding->setOwner(pCurrentBuilding->getOwner());
                targetTerrain->setBuilding(pBuilding);
            }

            spUnit pCurrentUnit = sourceTerrain->getSpUnit();
            if (pCurrentUnit.get() != nullptr)
            {
                spUnit pUnit = MemoryManagement::create<Unit>(pCurrentUnit->getUnitID(), pCurrentUnit->getOwner(), false, this);
                targetTerrain->setUnit(pUnit);
                pUnit->setAiMode(pCurrentUnit->getAiMode());
            }
        }
    }

    m_entityIndex.rebuildFromMap(*this);
    updateSprites(-1, -1, true);
    centerMap(getMapWidth() / 2, getMapHeight() / 2);
    Mainapp::getInstance()->continueRendering();
}

void GameMap::rotateY90()
{
    Mainapp::getInstance()->pauseRendering();
    m_entityIndex.clear();
    qint32 currentHeigth = getMapHeight();
    qint32 currentWidth = getMapWidth();
    // upper left quarter gets rotated to lower left
    for (qint32 y = 0; y < currentHeigth / 2; y++)
    {
        for (qint32 x = 0; x < currentWidth / 2; x++)
        {
            spTerrain sourceTerrain = m_fields[fieldIndex(x, y)];
            qint32 targetX = currentWidth / 2 - x - 1;
            qint32 targetY = currentHeigth - y - 1;
            spTerrain targetTerrain = m_fields[fieldIndex(targetX, targetY)];
            targetTerrain->detachAndRemove();
            targetTerrain = Terrain::createTerrain(sourceTerrain->getTerrainID(), targetX, targetY, sourceTerrain->getBaseTerrainID(), this);
            m_rowSprites[targetY]->addChild(targetTerrain);
            setField(targetX, targetY, targetTerrain);
            targetTerrain->setPosition(targetX * m_imagesize, targetY * m_imagesize);

            spBuilding pCurrentBuilding = sourceTerrain->getSpBuilding();
            if (sourceTerrain->getBuilding() != nullptr)
            {
                spBuilding pBuilding = MemoryManagement::create<Building>(pCurrentBuilding->getBuildingID(), this);
                pBuilding->setOwner(pCurrentBuilding->getOwner());
                targetTerrain->setBuilding(pBuilding);
            }

            spUnit pCurrentUnit = sourceTerrain->getSpUnit();
            if (pCurrentUnit.get() != nullptr)
            {
                spUnit pUnit = MemoryManagement::create<Unit>(pCurrentUnit->getUnitID(), pCurrentUnit->getOwner(), false, this);
                targetTerrain->setUnit(pUnit);
                pUnit->setAiMode(pCurrentUnit->getAiMode());
            }
        }
    }
    // lower right quarter gets rotated to upper right
    qint32 startY = GlobalUtils::roundUp(static_cast<float>(currentHeigth) / 2.0f);
    qint32 startX = GlobalUtils::roundUp(static_cast<float>(currentWidth) / 2.0f);
    for (qint32 y = startY; y < currentHeigth; y++)
    {
        for (qint32 x = startX; x < currentWidth; x++)
        {
            spTerrain sourceTerrain = m_fields[fieldIndex(x, y)];
            qint32 targetX = currentWidth - 1 - (x - startX);
            qint32 targetY = currentHeigth - y - 1;
            spTerrain targetTerrain = m_fields[fieldIndex(targetX, targetY)];
            targetTerrain->detachAndRemove();
            targetTerrain = Terrain::createTerrain(sourceTerrain->getTerrainID(), targetX, targetY, sourceTerrain->getBaseTerrainID(), this);
            m_rowSprites[targetY]->addChild(targetTerrain);
            setField(targetX, targetY, targetTerrain);
            targetTerrain->setPosition(targetX * m_imagesize, targetY * m_imagesize);

            spBuilding pCurrentBuilding = sourceTerrain->getSpBuilding();
            if (sourceTerrain->getBuilding() != nullptr)
            {
                spBuilding pBuilding = MemoryManagement::create<Building>(pCurrentBuilding->getBuildingID(), this);
                pBuilding->setOwner(pCurrentBuilding->getOwner());
                targetTerrain->setBuilding(pBuilding);
            }

            spUnit pCurrentUnit = sourceTerrain->getSpUnit();
            if (pCurrentUnit.get() != nullptr)
            {
                spUnit pUnit = MemoryManagement::create<Unit>(pCurrentUnit->getUnitID(), pCurrentUnit->getOwner(), false, this);
                targetTerrain->setUnit(pUnit);
                pUnit->setAiMode(pCurrentUnit->getAiMode());
            }
        }
    }

    m_entityIndex.rebuildFromMap(*this);
    updateSprites(-1, -1, true);
    centerMap(getMapWidth() / 2, getMapHeight() / 2);
    Mainapp::getInstance()->continueRendering();
}

void GameMap::flipY()
{
    Mainapp::getInstance()->pauseRendering();
    m_entityIndex.clear();
    qint32 currentHeigth = getMapHeight();
    qint32 currentWidth = getMapWidth();
    for (qint32 y = currentHeigth / 2; y < currentHeigth; y++)
    {
        for (qint32 x = 0; x < currentWidth; x++)
        {
            spTerrain currentTerrain = m_fields[fieldIndex(x, y)];
            currentTerrain->detachAndRemove();
            spTerrain flipTerrain = m_fields[fieldIndex(x, currentHeigth - y - 1)];
            spTerrain pTerrain = Terrain::createTerrain(flipTerrain->getTerrainID(), x, y, flipTerrain->getBaseTerrainID(), this);
            m_rowSprites[y]->addChild(pTerrain);
            setField(x, y, pTerrain);
            pTerrain->setPosition(x * m_imagesize, y * m_imagesize);

            spBuilding pCurrentBuilding = flipTerrain->getSpBuilding();
            if (flipTerrain->getBuilding() != nullptr)
            {
                spBuilding pBuilding = MemoryManagement::create<Building>(pCurrentBuilding->getBuildingID(), this);
                pBuilding->setOwner(pCurrentBuilding->getOwner());
                pTerrain->setBuilding(pBuilding);
            }

            spUnit pCurrentUnit = flipTerrain->getSpUnit();
            if (pCurrentUnit.get() != nullptr)
            {
                spUnit pUnit = MemoryManagement::create<Unit>(pCurrentUnit->getUnitID(), pCurrentUnit->getOwner(), false, this);
                pTerrain->setUnit(pUnit);
                pUnit->setAiMode(pCurrentUnit->getAiMode());
            }
        }
    }
    m_entityIndex.rebuildFromMap(*this);
    updateSprites(-1, -1, true);
    centerMap(getMapWidth() / 2, getMapHeight() / 2);
    Mainapp::getInstance()->continueRendering();
}

void GameMap::rotateY()
{
    Mainapp::getInstance()->pauseRendering();
    m_entityIndex.clear();
    qint32 currentHeigth = getMapHeight();
    qint32 currentWidth = getMapWidth();
    for (qint32 y = currentHeigth / 2; y < currentHeigth; y++)
    {
        for (qint32 x = 0; x < currentWidth; x++)
        {
            spTerrain currentTerrain = m_fields[fieldIndex(x, y)];
            currentTerrain->detachAndRemove();
            spTerrain flipTerrain = m_fields[fieldIndex(currentWidth - x - 1, currentHeigth - y - 1)];
            spTerrain pTerrain = Terrain::createTerrain(flipTerrain->getTerrainID(), x, y, flipTerrain->getBaseTerrainID(), this);
            m_rowSprites[y]->addChild(pTerrain);
            setField(x, y, pTerrain);
            pTerrain->setPosition(x * m_imagesize, y * m_imagesize);

            spBuilding pCurrentBuilding = flipTerrain->getSpBuilding();
            if (flipTerrain->getBuilding() != nullptr)
            {
                spBuilding pBuilding = MemoryManagement::create<Building>(pCurrentBuilding->getBuildingID(), this);
                pBuilding->setOwner(pCurrentBuilding->getOwner());
                pTerrain->setBuilding(pBuilding);
            }

            spUnit pCurrentUnit = flipTerrain->getSpUnit();
            if (pCurrentUnit.get() != nullptr)
            {
                spUnit pUnit = MemoryManagement::create<Unit>(pCurrentUnit->getUnitID(), pCurrentUnit->getOwner(), false, this);
                pTerrain->setUnit(pUnit);
                pUnit->setAiMode(pCurrentUnit->getAiMode());
            }
        }
    }
    m_entityIndex.rebuildFromMap(*this);
    updateSprites(-1, -1, true);
    centerMap(getMapWidth() / 2, getMapHeight() / 2);
    Mainapp::getInstance()->continueRendering();
}

void GameMap::rotate90()
{
    Mainapp::getInstance()->pauseRendering();
    m_entityIndex.clear();
    qint32 currentHeigth = getMapHeight();
    qint32 currentWidth = getMapWidth();
    // upper left quarter gets rotated to upper right
    for (qint32 y = 0; y < currentHeigth / 2; y++)
    {
        for (qint32 x = 0; x < currentWidth / 2; x++)
        {
            spTerrain sourceTerrain = m_fields[fieldIndex(x, y)];
            qint32 targetX = currentWidth - y - 1;
            qint32 targetY = x;
            if (onMap(x, y))
            {
                spTerrain targetTerrain = m_fields[fieldIndex(targetX, targetY)];
                targetTerrain->detachAndRemove();
                targetTerrain = Terrain::createTerrain(sourceTerrain->getTerrainID(), targetX, targetY, sourceTerrain->getBaseTerrainID(), this);
                m_rowSprites[targetY]->addChild(targetTerrain);
                setField(targetX, targetY, targetTerrain);
                targetTerrain->setPosition(targetX * m_imagesize, targetY * m_imagesize);

                spBuilding pCurrentBuilding = sourceTerrain->getSpBuilding();
                if (sourceTerrain->getBuilding() != nullptr)
                {
                    spBuilding pBuilding = MemoryManagement::create<Building>(pCurrentBuilding->getBuildingID(), this);
                    pBuilding->setOwner(pCurrentBuilding->getOwner());
                    targetTerrain->setBuilding(pBuilding);
                }

                spUnit pCurrentUnit = sourceTerrain->getSpUnit();
                if (pCurrentUnit.get() != nullptr)
                {
                    spUnit pUnit = MemoryManagement::create<Unit>(pCurrentUnit->getUnitID(), pCurrentUnit->getOwner(), false, this);
                    targetTerrain->setUnit(pUnit);
                    pUnit->setAiMode(pCurrentUnit->getAiMode());
                }
            }
        }
    }

    // upper left quarter gets rotated to lower left
    for (qint32 y = 0; y < currentHeigth / 2; y++)
    {
        for (qint32 x = 0; x < currentWidth / 2; x++)
        {
            spTerrain sourceTerrain = m_fields[fieldIndex(x, y)];
            qint32 targetX = y;
            qint32 targetY = currentHeigth - x - 1;
            if (onMap(x, y))
            {
                spTerrain targetTerrain = m_fields[fieldIndex(targetX, targetY)];
                targetTerrain->detachAndRemove();
                targetTerrain = Terrain::createTerrain(sourceTerrain->getTerrainID(), targetX, targetY, sourceTerrain->getBaseTerrainID(), this);
                m_rowSprites[targetY]->addChild(targetTerrain);
                setField(targetX, targetY, targetTerrain);
                targetTerrain->setPosition(targetX * m_imagesize, targetY * m_imagesize);

                spBuilding pCurrentBuilding = sourceTerrain->getSpBuilding();
                if (sourceTerrain->getBuilding() != nullptr)
                {
                    spBuilding pBuilding = MemoryManagement::create<Building>(pCurrentBuilding->getBuildingID(), this);
                    pBuilding->setOwner(pCurrentBuilding->getOwner());
                    targetTerrain->setBuilding(pBuilding);
                }

                spUnit pCurrentUnit = sourceTerrain->getSpUnit();
                if (pCurrentUnit.get() != nullptr)
                {
                    spUnit pUnit = MemoryManagement::create<Unit>(pCurrentUnit->getUnitID(), pCurrentUnit->getOwner(), false, this);
                    targetTerrain->setUnit(pUnit);
                    pUnit->setAiMode(pCurrentUnit->getAiMode());
                }
            }
        }
    }

    // upper left quarter gets rotated to lower right
    for (qint32 y = 0; y < currentHeigth / 2; y++)
    {
        for (qint32 x = 0; x < currentWidth / 2; x++)
        {
            spTerrain sourceTerrain = m_fields[fieldIndex(x, y)];
            qint32 targetX = currentWidth - x - 1;
            qint32 targetY = currentHeigth - y - 1;
            if (onMap(x, y))
            {
                spTerrain targetTerrain = m_fields[fieldIndex(targetX, targetY)];
                targetTerrain->detachAndRemove();
                targetTerrain = Terrain::createTerrain(sourceTerrain->getTerrainID(), targetX, targetY, sourceTerrain->getBaseTerrainID(), this);
                m_rowSprites[targetY]->addChild(targetTerrain);
                setField(targetX, targetY, targetTerrain);
                targetTerrain->setPosition(targetX * m_imagesize, targetY * m_imagesize);

                spBuilding pCurrentBuilding = sourceTerrain->getSpBuilding();
                if (sourceTerrain->getBuilding() != nullptr)
                {
                    spBuilding pBuilding = MemoryManagement::create<Building>(pCurrentBuilding->getBuildingID(), this);
                    pBuilding->setOwner(pCurrentBuilding->getOwner());
                    targetTerrain->setBuilding(pBuilding);
                }

                spUnit pCurrentUnit = sourceTerrain->getSpUnit();
                if (pCurrentUnit.get() != nullptr)
                {
                    spUnit pUnit = MemoryManagement::create<Unit>(pCurrentUnit->getUnitID(), pCurrentUnit->getOwner(), false, this);
                    targetTerrain->setUnit(pUnit);
                    pUnit->setAiMode(pCurrentUnit->getAiMode());
                }
            }
        }
    }


    m_entityIndex.rebuildFromMap(*this);
    updateSprites(-1, -1, true);
    centerMap(getMapWidth() / 2, getMapHeight() / 2);
    Mainapp::getInstance()->continueRendering();
}
