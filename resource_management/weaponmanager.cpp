#include <QFileInfo>

#include "coreengine/virtualpaths.h"

#include "resource_management/weaponmanager.h"

#include "game/unit.h"

#include "modding/csvtableimporter.h"

float WeaponManager::getBaseDamage(const QString & weaponID, Unit* pDefender)
{
    if (!weaponID.isEmpty())
    {
        Interpreter* pInterpreter = Interpreter::getInstance();
        if (QJSValue func = pInterpreter->tryResolveSlot(weaponID, JsCallbackId::GetBaseDamage);
            func.isCallable())
        {
            double fastDamage = -1.0;
            if (pInterpreter->vanillaFastPaths().tryGetWeaponBaseDamage(func, weaponID, pDefender, fastDamage))
            {
                return static_cast<float>(fastDamage);
            }
            QJSValue erg = pInterpreter->invokeResolved(func, JsThis::getJsThis(pDefender));
            if (erg.isNumber())
            {
                return erg.toNumber();
            }
        }
    }
    return -1.0f;
}

float WeaponManager::getEnviromentDamage(const QString & weaponID, const QString & terrainID)
{
    Interpreter* pInterpreter = Interpreter::getInstance();
    if (QJSValue func = pInterpreter->tryResolveSlot(weaponID, JsCallbackId::GetEnviromentDamage);
        func.isCallable())
    {
        QJSValue erg = pInterpreter->invokeResolved(func, pInterpreter->internString(terrainID));
        if (erg.isNumber())
        {
            return erg.toNumber();
        }
    }
    return -1.0f;
}

QString WeaponManager::getWeaponName(const QString & id)
{
    return getName(id);
}

void WeaponManager::loadAll()
{
    RessourceManagement<WeaponManager>::loadAll();
    // import csv tables
    // clean up temp folder
    Interpreter* pInterpreter = Interpreter::getInstance();
    QTemporaryDir tempDir = Settings::getInstance()->newTempDir();
    QStringList data;
    QFile file(VirtualPaths::find("resources/scripts/weapons/weapon_csv_import.txt"));
    if (file.open(QIODevice::ReadOnly))
    {
        QTextStream stream(&file);
        QString jsHeader = stream.readAll();
        QStringList searchPaths = getSearchPaths();
        for (auto & path : searchPaths)
        {
            QString jsData = CsvTableImporter::ImportCsvTable(path + "/weapontable.csv", jsHeader, "damageTable", data);
            if (!jsData.isEmpty())
            {
                m_loadedRessources.append(data);
                pInterpreter->loadScript(jsData, tempDir.path() + "/weaponttable.js");
            }
        }
    }
    else
    {
        CONSOLE_PRINT("Failed to open file " + file.fileName(), GameConsole::eERROR);
    }
    rebuildIdIndex();
}
