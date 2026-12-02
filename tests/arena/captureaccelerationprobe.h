#pragma once

#include <QObject>
#include <QVariantMap>

namespace CaptureAccelerationProbe
{
QVariantMap run(QObject* pContext, const QVariantMap & arguments);
}
