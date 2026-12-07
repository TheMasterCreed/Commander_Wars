#include <QFileInfo>
#include <QDirIterator>

#include "coreengine/virtualpaths.h"

#include "resource_management/movementtablemanager.h"

#include "modding/csvtableimporter.h"

#include "game/unit.h"
#include "game/terrain.h"
#include "game/gamemap.h"

MovementTableManager::MovementTableManager()
    : RessourceManagement<MovementTableManager>("",
                                                "/scripts/movementtables")
{
    Interpreter::setCppOwnerShip(this);
#ifdef GRAPHICSUPPORT
    setObjectName("MovementTableManager");
#endif
}

void MovementTableManager::loadAll()
{
    RessourceManagement<MovementTableManager>::loadAll();
    // import csv tables
    // clean up temp folder
    Interpreter* pInterpreter = Interpreter::getInstance();
    QTemporaryDir tempDir = Settings::getInstance()->newTempDir();
    QStringList data;
    QFile file(VirtualPaths::find("resources/scripts/movementtables/movement_csv_import.txt"));
    if (file.open(QIODevice::ReadOnly))
    {
        QTextStream stream(&file);
        QString jsHeader = stream.readAll();
        QStringList searchPaths = getSearchPaths();
        for (auto & path : searchPaths)
        {
            QString jsData = CsvTableImporter::ImportCsvTable(path + "/movementtables.csv", jsHeader, "movementpointsTable", data);
            if (!jsData.isEmpty())
            {
                m_loadedRessources.append(data);
                pInterpreter->loadScript(jsData, tempDir.path() + "/movementtable.js");
            }
        }
    }
    else
    {
        CONSOLE_PRINT("Failed to open file " + file.fileName(), GameConsole::eERROR);
    }
    m_loadedRessources.sort();
    rebuildIdIndex();
}

QString MovementTableManager::getMovementName(const QString & id)
{
    return getName(id);
}

QStringList MovementTableManager::getMovementTypes()
{
    return getLoadedRessources();
}

namespace
{
    qint32 getBaseMovementPointsImpl(JsObjectRef* pMoveRef, const QString & movementID,
                                     Terrain* pTerrain, Terrain* pCurrentTerrain, Unit* pUnit, bool trapChecking)
    {
        Interpreter* pInterpreter = Interpreter::getInstance();
        QJSValue func = (pMoveRef != nullptr)
                            ? pInterpreter->tryResolveSlot(*pMoveRef, movementID, JsCallbackId::GetMovementpoints)
                            : pInterpreter->tryResolveSlot(movementID, JsCallbackId::GetMovementpoints);
        if (func.isCallable())
        {
            qint32 fastCost = -1;
            if (pInterpreter->vanillaFastPaths().tryGetMovementPoints(func, pMoveRef, movementID,
                                                                      pTerrain, pCurrentTerrain, pUnit, fastCost))
            {
                return fastCost;
            }
            QJSValue ret = pInterpreter->invokeResolved(func,
                                                        JsThis::getJsThis(pTerrain),
                                                        JsThis::getJsThis(pUnit),
                                                        JsThis::getJsThis(pCurrentTerrain),
                                                        trapChecking,
                                                        GameMap::getMapJsThis(pCurrentTerrain->getMap()));
            if (ret.isNumber())
            {
                return ret.toInt();
            }
        }
        return -1;
    }
}

qint32 MovementTableManager::getBaseMovementPoints(JsObjectRef& movementRef, const QString & movementID, Terrain* pTerrain, Terrain* pCurrentTerrain, Unit* pUnit, bool trapChecking)
{
    return getBaseMovementPointsImpl(&movementRef, movementID, pTerrain, pCurrentTerrain, pUnit, trapChecking);
}

qint32 MovementTableManager::getBaseMovementPoints(const QString & movementID, Terrain* pTerrain, Terrain* pCurrentTerrain, Unit* pUnit, bool trapChecking)
{
    return getBaseMovementPointsImpl(nullptr, movementID, pTerrain, pCurrentTerrain, pUnit, trapChecking);
}

bool MovementTableManager::getSupportsFastPfs(const QString & movementID)
{
    Interpreter* pInterpreter = Interpreter::getInstance();
    if (QJSValue func = pInterpreter->tryResolveSlot(movementID, JsCallbackId::GetSupportsFastPfs);
        func.isCallable())
    {
        QJSValue ret = pInterpreter->invokeResolved(func);
        if (ret.isBool())
        {
            return ret.toBool();
        }
    }
    return true;
}
