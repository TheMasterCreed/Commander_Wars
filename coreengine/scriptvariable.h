#ifndef SCRIPTVARIABLE_H
#define SCRIPTVARIABLE_H

#include <cstdint>
#include <memory>

#include <QObject>
#include <QBuffer>
#include <QDataStream>
#include <QVector>
#include <QPoint>

#include "coreengine/fileserializable.h"

class ScriptVariable;
using spScriptVariable = std::shared_ptr<ScriptVariable>;

class ScriptVariable final : public QObject, public FileSerializable
{
    Q_OBJECT
public:
    explicit ScriptVariable(QString id);
    explicit ScriptVariable();
    virtual ~ScriptVariable() = default;

    virtual void serializeObject(QDataStream& pStream) const override;
    virtual void deserializeObject(QDataStream& pStream) override;
    inline virtual qint32 getVersion() const override
    {
        return 2;
    }

    template<typename ListType>
    void writeList(const QList<ListType> & list)
    {
        resetBufferForWrite();
        *m_pActionData << static_cast<qint32>(list.size());
        for (qint32 i = 0; i < list.size(); i++)
        {
            *m_pActionData << list[i];
        }
        m_storageKind = StorageKind::Buffer;
        m_modified = true;
    }

    template<typename ListType>
    QList<ListType> readList()
    {
        QList<ListType> ret;
        if (m_storageKind == StorageKind::Empty)
        {
            return ret;
        }
        materializeBuffer();
        m_pBuffer->seek(0);
        if (m_pBuffer->size() > 0)
        {
            qint32 size = 0;
            *m_pActionData >> size;
            for (qint32 i = 0; i < size; i++)
            {
                ListType type;
                *m_pActionData >> type;
                ret.append(type);
            }
        }
        return ret;
    }

    template<typename type>
    void writeData(type data)
    {
        resetBufferForWrite();
        *m_pActionData << data;
        m_storageKind = StorageKind::Buffer;
        m_modified = true;
    }

    template<typename type>
    type readData()
    {
        type data = 0;
        if (m_storageKind == StorageKind::Empty)
        {
            return data;
        }
        materializeBuffer();
        m_pBuffer->seek(0);
        if (m_pBuffer->size() > 0)
        {
            *m_pActionData >> data;
        }
        return data;
    }

    bool getModified() const;
    const QString & getStoredId() const
    {
        return m_Id;
    }
    bool hasUsableStoredDataStream() const;
    const QByteArray & getStoredData() const
    {
        return m_buffer.data();
    }

public slots:
    QString getId() const;
    void writeDataListInt32(const QVector<qint32> & data);
    QVector<qint32> readDataListInt32();
    QStringList readDataListString();
    void writeDataListString(const QStringList & data);
    void writeDataString(const QString & data);
    QString readDataString();
    void writeDataInt32(qint32 data);
    qint32 readDataInt32();
    void writeDataUint32(quint32 data);
    quint32 readDataUint32();
    void writeDataFloat(float data);
    float readDataFloat();
    void writeDataBool(bool data);
    bool readDataBool();

private:
    enum class StorageKind : std::uint8_t
    {
        Empty = 0,
        Buffer,
        Int32,
        Uint32,
        Float,
        Bool,
        String,
    };

    union ScalarValue
    {
        qint32 i32{0};
        quint32 u32;
        float f32;
        bool b;
    };

    void ensureBuffer();
    void resetBufferForWrite();
    void materializeBuffer();
    void clearInlineStringAndBuffer();

    QString m_Id;
    StorageKind m_storageKind{StorageKind::Empty};
    ScalarValue m_scalar{};
    QString m_stringValue;
    std::unique_ptr<QBuffer> m_pBuffer;
    std::unique_ptr<QDataStream> m_pActionData;
    bool m_modified{false};
};

Q_DECLARE_INTERFACE(ScriptVariable, "ScriptVariable");

#endif // SCRIPTVARIABLE_H
