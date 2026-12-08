#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QList>
#include <QSet>

#include "coreengine/virtualpaths.h"

QList<VirtualPaths::SearchPathInfo> VirtualPaths::m_searchPath;

QString VirtualPaths::normalizedPath(const QFileInfo& info)
{
    QString path = info.canonicalFilePath();
    if (path.isEmpty())
    {
        path = info.absoluteFilePath();
    }
    path = QDir::cleanPath(path);
#ifdef _WIN32
    path = path.toLower();
#endif
    return path;
}

void VirtualPaths::setSearchPath(const QString& userPath, const QStringList& mods)
{
    CONSOLE_PRINT("Initializing VFS...", GameConsole::eINFO);

    m_searchPath.clear();

    m_searchPath.append({ userPath });
    const QString normUser = normalizedPath(QFileInfo(userPath));
#ifdef DEPLOY_RESOURCES_AS_FOLDER
    const QString appDir = QCoreApplication::applicationDirPath();
    const QString normApp = normalizedPath(QFileInfo(appDir));
#endif
#ifndef USEAPPCONFIGPATH
    const QString normCwd = normalizedPath(QFileInfo("."));
#endif

    // Mount all mods ahead of base "." and appDir so mod scripts always override base resources.
    for (const auto & mod : std::as_const(mods))
    {
        QSet<QString> seenModRoots;
        const auto addModRoot = [&](const QString& candidate) {
            const QString norm = normalizedPath(QFileInfo(candidate));
            if (!seenModRoots.contains(norm))
            {
                seenModRoots.insert(norm);
                m_searchPath.append({ candidate, true });
            }
        };
        addModRoot(userPath + mod);
#ifdef DEPLOY_RESOURCES_AS_FOLDER
        addModRoot(appDir + "/" + mod);
#ifdef __linux__
        addModRoot(appDir + "/../share/commander_wars/" + mod);
#endif
#endif
#ifndef USEAPPCONFIGPATH
        addModRoot("./" + mod);
#endif
        m_searchPath.append({ oxygine::Resource::RCC_PREFIX_PATH + mod, true });
    }

#ifndef USEAPPCONFIGPATH
    // Mount cwd after mods so base resources never shadow mod overrides when --userPath != cwd.
    if (normCwd != normUser
#ifdef DEPLOY_RESOURCES_AS_FOLDER
        && normCwd != normApp
#endif
    )
    {
        m_searchPath.append({ "." });
    }
#endif

#ifdef DEPLOY_RESOURCES_AS_FOLDER
    m_searchPath.append({ appDir });

#ifdef __linux__
    m_searchPath.append({ appDir + "/../share/commander_wars" });
#endif
#endif

    m_searchPath.append({ oxygine::Resource::RCC_PREFIX_PATH });

    for (auto & path : m_searchPath)
    {
        CONSOLE_PRINT("- Path: " + path.root + (path.isModPath ? " (mod data)" : ""), GameConsole::eINFO);
    }
}

VirtualPaths::ProcessedName VirtualPaths::processName(const QString& pName)
{
    // Strip leading slashes
    QString name = pName;
    while (name.startsWith("/"))
    {
        name = name.last(name.length() - 1);
    }
    // Search for the root directory itself.
    ProcessedName result{""};
    // Search for the resources directory itself.
    if (name == "resources" || name == "resources/")
    {
        result = ProcessedName { "/" + name, name.last(name.length() - 9), true };
    }
    // Search for a file in the resources directory
    else if (name.startsWith("resources/"))
    {
        result = ProcessedName { "/" + name, name.last(name.length() - 9), true };
    }
    else if (name.contains(":/"))
    {
        result = ProcessedName { "" };
    }
    // Search for a file anywhere else
    else
    {
        result = ProcessedName { "/" + name };
    }
    return result;
}

QString VirtualPaths::find(const QString& pName, bool checkMods)
{
    auto name = processName(pName);

    QString newPath;
    for (const auto & path : std::as_const(m_searchPath))
    {
        if (!checkMods && path.isModPath)
        {
            continue;
        }

        newPath = path.root + name.path;
        if (QFileInfo::exists(newPath))
        {
            return newPath;
        }
        else if (name.isResources && path.isModPath)
        {
            newPath = path.root + name.resourcesPath;
            if (QFileInfo::exists(newPath))
            {
                return newPath;
            }
        }
    }
    return "";
}

QStringList VirtualPaths::createSearchPathInternal(const QString& pName, bool checkMods, bool firstPriority)
{
    auto name = processName(pName);

    QStringList list;
    QString newPath;
    for (auto & path : m_searchPath)
    {
        if (!checkMods && path.isModPath)
        {
            continue;
        }

        newPath = path.root + name.path;
        list.append(newPath);

        if (name.isResources && path.isModPath)
        {
            newPath = path.root + name.resourcesPath;
            list.append(newPath);
        }
    }

    if (!firstPriority)
    {
        std::reverse(list.begin(), list.end());
    }
    return list;
}

QStringList VirtualPaths::findAllInternal(const QString& pName, bool checkMods, bool firstPriority)
{
    auto name = processName(pName);

    QStringList list;
    QString newPath;
    for (const auto & path : std::as_const(m_searchPath))
    {
        if (!checkMods && path.isModPath)
        {
            continue;
        }

        newPath = path.root + name.path;
        if (QFileInfo::exists(newPath))
        {
            list.append(newPath);
        }

        if (name.isResources && path.isModPath)
        {
            newPath = path.root + name.resourcesPath;
            if (QFileInfo::exists(newPath))
            {
                list.append(newPath);
            }
        }
    }

    if (!firstPriority)
    {
        std::reverse(list.begin(), list.end());
    }
    return list;
}

QFileInfoList VirtualPaths::list(const QString& name, const QStringList& filters, bool checkMods)
{
    QSet<QString> foundBaseNames;
    QFileInfoList infoList;
    QDir upDir(name + "/..");
    if (upDir.exists())
    {
        infoList.append(QFileInfo(upDir.filesystemAbsolutePath()));
    }
    auto paths = VirtualPaths::createSearchPathRev(name, checkMods);
    for (const auto & path : std::as_const(paths))
    {
        QFileInfo pathInfo(path);
        if (pathInfo.exists() && pathInfo.isDir())
        {
            for (const auto & entry : QDir(path).entryInfoList(QDir::Dirs))
            {
                if (!foundBaseNames.contains(entry.baseName()))
                {
                    infoList.append(entry);
                    foundBaseNames.insert(entry.baseName());
                }
            }

            if (!filters.isEmpty())
            {
                for (const auto & entry : QDir(path).entryInfoList(filters, QDir::Files))
                {
                    if (!foundBaseNames.contains(entry.baseName()))
                    {
                        infoList.append(entry);
                        foundBaseNames.insert(entry.baseName());
                    }
                }
            }
        }
    }

    return infoList;
}

namespace
{
    QString normalizePathForPrefix(const QString& rawPath)
    {
        if (rawPath.startsWith(QStringLiteral(":/")))
        {
            qsizetype pos = 2;
            while (pos < rawPath.size() && rawPath.at(pos) == QLatin1Char('/'))
            {
                ++pos;
            }
            const QString cleaned = (pos < rawPath.size()) ? QDir::cleanPath(rawPath.mid(pos)) : QString();
            QString result = (cleaned.isEmpty() || cleaned == QStringLiteral("."))
                                 ? QStringLiteral(":/")
                                 : (QStringLiteral(":/") + cleaned);
            if (result.endsWith(QLatin1Char('/')) && result.size() > 2)
            {
                result.chop(1);
            }
#ifdef _WIN32
            result = result.toLower();
#endif
            return result;
        }
        QFileInfo info(rawPath);
        QString result = info.canonicalFilePath();
        if (result.isEmpty())
        {
            result = info.absoluteFilePath();
        }
        result = QDir::cleanPath(result);
        if (result.endsWith(QLatin1Char('/')) && result.size() > 1)
        {
            result.chop(1);
        }
#ifdef _WIN32
        result = result.toLower();
#endif
        return result;
    }
}

bool VirtualPaths::isModPath(const QString& filePath)
{
    const QString target = normalizePathForPrefix(filePath);
    if (target.isEmpty())
    {
        return false;
    }

    qsizetype bestLen = -1;
    bool bestIsMod = false;
    for (const auto & entry : std::as_const(m_searchPath))
    {
        const QString root = normalizePathForPrefix(entry.root);
        if (root.isEmpty())
        {
            continue;
        }
        const bool exactMatch = (target == root);
        const bool prefixMatch = !exactMatch &&
                                 target.startsWith(root) &&
                                 (root.endsWith(QLatin1Char('/')) ||
                                  (target.size() > root.size() && target.at(root.size()) == QLatin1Char('/')));
        if ((exactMatch || prefixMatch) && root.size() > bestLen)
        {
            bestLen = root.size();
            bestIsMod = entry.isModPath;
        }
    }
    if (bestIsMod)
    {
        return true;
    }
    return target.contains(QStringLiteral("/mods/"));
}
