#include "coreengine/scriptvariable.h"
#include "coreengine/interpreter.h"
#include "coreengine/filesupport.h"

ScriptVariable::ScriptVariable(QString id)
    : m_Id(std::move(id))
{
#ifdef GRAPHICSUPPORT
    setObjectName("ScriptVariable");
#endif
    Interpreter::setCppOwnerShip(this);
}

ScriptVariable::ScriptVariable()
{
#ifdef GRAPHICSUPPORT
    setObjectName("ScriptVariable");
#endif
    Interpreter::setCppOwnerShip(this);
}

void ScriptVariable::ensureBuffer()
{
    if (m_pBuffer == nullptr)
    {
        m_pBuffer = std::make_unique<QBuffer>();
        m_pBuffer->open(QIODevice::ReadWrite);
        m_pActionData = std::make_unique<QDataStream>(m_pBuffer.get());
        m_pActionData->setVersion(QDataStream::Version::Qt_6_5);
    }
}

void ScriptVariable::resetBufferForWrite()
{
    m_stringValue.clear();
    ensureBuffer();
    m_pBuffer->close();
    m_pBuffer->setData(QByteArray());
    m_pBuffer->open(QIODevice::ReadWrite);
    m_pBuffer->seek(0);
}

void ScriptVariable::clearInlineStringAndBuffer()
{
    m_stringValue.clear();
    if (m_pBuffer != nullptr)
    {
        m_pActionData.reset();
        m_pBuffer.reset();
    }
}

void ScriptVariable::materializeBuffer()
{
    if (m_storageKind == StorageKind::Buffer)
    {
        ensureBuffer();
        return;
    }
    const StorageKind prevKind = m_storageKind;
    const ScalarValue prevScalar = m_scalar;
    const QString prevString = m_stringValue;
    resetBufferForWrite();
    switch (prevKind)
    {
        case StorageKind::Int32:
            *m_pActionData << prevScalar.i32;
            break;
        case StorageKind::Uint32:
            *m_pActionData << prevScalar.u32;
            break;
        case StorageKind::Float:
            *m_pActionData << prevScalar.f32;
            break;
        case StorageKind::Bool:
            *m_pActionData << prevScalar.b;
            break;
        case StorageKind::String:
            *m_pActionData << prevString;
            break;
        case StorageKind::Empty:
        case StorageKind::Buffer:
            break;
    }
    m_storageKind = StorageKind::Buffer;
}

void ScriptVariable::serializeObject(QDataStream& pStream) const
{
    pStream << getVersion();
    pStream << m_Id;
    QByteArray data;
    switch (m_storageKind)
    {
        case StorageKind::Empty:
            break;
        case StorageKind::Buffer:
            if (m_pBuffer != nullptr)
            {
                data = m_pBuffer->data();
            }
            break;
        case StorageKind::Int32:
        {
            QDataStream out(&data, QIODevice::WriteOnly);
            out.setVersion(QDataStream::Version::Qt_6_5);
            out << m_scalar.i32;
            break;
        }
        case StorageKind::Uint32:
        {
            QDataStream out(&data, QIODevice::WriteOnly);
            out.setVersion(QDataStream::Version::Qt_6_5);
            out << m_scalar.u32;
            break;
        }
        case StorageKind::Float:
        {
            QDataStream out(&data, QIODevice::WriteOnly);
            out.setVersion(QDataStream::Version::Qt_6_5);
            out << m_scalar.f32;
            break;
        }
        case StorageKind::Bool:
        {
            QDataStream out(&data, QIODevice::WriteOnly);
            out.setVersion(QDataStream::Version::Qt_6_5);
            out << m_scalar.b;
            break;
        }
        case StorageKind::String:
        {
            QDataStream out(&data, QIODevice::WriteOnly);
            out.setVersion(QDataStream::Version::Qt_6_5);
            out << m_stringValue;
            break;
        }
    }
    Filesupport::writeByteArray(pStream, data);
    pStream << m_modified;
}

void ScriptVariable::deserializeObject(QDataStream& pStream)
{
    qint32 version = 0;
    pStream >> version;
    pStream >> m_Id;
    auto data = Filesupport::readByteArray(pStream);
    if (data.isEmpty())
    {
        clearInlineStringAndBuffer();
        m_storageKind = StorageKind::Empty;
    }
    else
    {
        resetBufferForWrite();
        m_pBuffer->write(data);
        m_storageKind = StorageKind::Buffer;
    }
    if (version > 1)
    {
        pStream >> m_modified;
    }
}

bool ScriptVariable::hasUsableStoredDataStream() const
{
    // QBuffer adds Unbuffered to the requested access mode. A previous failed read persists on QDataStream.
    const auto access = m_buffer.openMode() & ~QIODevice::OpenMode(QIODevice::Unbuffered);
    return access == QIODevice::ReadWrite && m_actionData.status() == QDataStream::Ok &&
           m_actionData.device() == &m_buffer && m_actionData.byteOrder() == QDataStream::BigEndian &&
           m_actionData.version() == QDataStream::Qt_6_5;
}

bool ScriptVariable::getModified() const
{
    return m_modified;
}

QString ScriptVariable::getId() const
{
    return m_Id;
}

void ScriptVariable::writeDataListInt32(const QVector<qint32> & data)
{
    writeList(data);
}

QVector<qint32> ScriptVariable::readDataListInt32()
{
    return readList<qint32>();
}

QStringList ScriptVariable::readDataListString()
{
    return readList<QString>();
}

void ScriptVariable::writeDataListString(const QStringList & data)
{
    writeList(data);
}

void ScriptVariable::writeDataString(const QString & data)
{
    // Intentionally leaves m_modified unchanged to preserve upstream forHash semantics.
    if (m_pBuffer != nullptr)
    {
        m_pActionData.reset();
        m_pBuffer.reset();
    }
    m_stringValue = data;
    m_storageKind = StorageKind::String;
}

QString ScriptVariable::readDataString()
{
    if (m_storageKind == StorageKind::String)
    {
        return m_stringValue;
    }
    if (m_storageKind == StorageKind::Empty)
    {
        return QString();
    }
    materializeBuffer();
    m_pBuffer->seek(0);
    QString data;
    if (m_pBuffer->size() > 0)
    {
        *m_pActionData >> data;
    }
    return data;
}

void ScriptVariable::writeDataInt32(qint32 data)
{
    clearInlineStringAndBuffer();
    m_scalar.i32 = data;
    m_storageKind = StorageKind::Int32;
    m_modified = true;
}

qint32 ScriptVariable::readDataInt32()
{
    if (m_storageKind == StorageKind::Int32)
    {
        return m_scalar.i32;
    }
    if (m_storageKind == StorageKind::Empty)
    {
        return 0;
    }
    return readData<qint32>();
}

void ScriptVariable::writeDataUint32(quint32 data)
{
    clearInlineStringAndBuffer();
    m_scalar.u32 = data;
    m_storageKind = StorageKind::Uint32;
    m_modified = true;
}

quint32 ScriptVariable::readDataUint32()
{
    if (m_storageKind == StorageKind::Uint32)
    {
        return m_scalar.u32;
    }
    if (m_storageKind == StorageKind::Empty)
    {
        return 0;
    }
    return readData<quint32>();
}

void ScriptVariable::writeDataFloat(float data)
{
    clearInlineStringAndBuffer();
    m_scalar.f32 = data;
    m_storageKind = StorageKind::Float;
    m_modified = true;
}

float ScriptVariable::readDataFloat()
{
    if (m_storageKind == StorageKind::Float)
    {
        return m_scalar.f32;
    }
    if (m_storageKind == StorageKind::Empty)
    {
        return 0.0f;
    }
    return readData<float>();
}

void ScriptVariable::writeDataBool(bool data)
{
    clearInlineStringAndBuffer();
    m_scalar.b = data;
    m_storageKind = StorageKind::Bool;
    m_modified = true;
}

bool ScriptVariable::readDataBool()
{
    if (m_storageKind == StorageKind::Bool)
    {
        return m_scalar.b;
    }
    if (m_storageKind == StorageKind::Empty)
    {
        return false;
    }
    return readData<bool>();
}
