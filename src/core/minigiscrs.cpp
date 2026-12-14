#include "minigiscrs.h"

#include <QCryptographicHash>
#include <QHash>
#include <QMutex>
#include <QMutexLocker>

#include <ogr_spatialref.h>

namespace minigis
{
namespace
{

/**
 * WKT de los SRC sin codigo, por id sintetico. Se protege con mutex porque el
 * cargador de capas construye el SRS de destino desde su hilo de trabajo.
 */
QMutex gCustomMutex;
QHash<int, QString> gCustomCrs;

} // namespace

bool isSyntheticCrs(int crsId)
{
  return crsId >= kSyntheticCrsBase;
}

int epsgOfCrs(int crsId)
{
  return crsId > 0 && !isSyntheticCrs(crsId) ? crsId : 0;
}

QString crsDefinition(int crsId)
{
  if (crsId <= 0)
    return QString();

  if (!isSyntheticCrs(crsId))
    return QStringLiteral("EPSG:%1").arg(crsId);

  QMutexLocker locker(&gCustomMutex);
  return gCustomCrs.value(crsId);
}

QString crsCacheKey(const QString &definition)
{
  const QString trimmed = definition.trimmed();
  if (trimmed.isEmpty())
    return QString();

  return QString::fromLatin1(
    QCryptographicHash::hash(trimmed.toUtf8(), QCryptographicHash::Sha256).toHex().left(16));
}

QString crsLabel(int crsId)
{
  if (crsId <= 0)
    return QStringLiteral("SRC desconocido");
  if (!isSyntheticCrs(crsId))
    return QStringLiteral("EPSG:%1").arg(crsId);
  return QStringLiteral("SRC propio (sin codigo EPSG)");
}

int registerCustomCrs(const QString &wkt)
{
  const QString trimmed = wkt.trimmed();
  if (trimmed.isEmpty())
    return 0;

  // Id estable a partir del WKT: el mismo proyecto reabierto da el mismo id, y
  // asi coinciden las claves de cache entre sesiones de la misma vista.
  int id = kSyntheticCrsBase + static_cast<int>(qHash(trimmed) & 0x1FFFFFFF);

  QMutexLocker locker(&gCustomMutex);
  while (true)
  {
    const auto existing = gCustomCrs.constFind(id);
    if (existing == gCustomCrs.constEnd())
    {
      gCustomCrs.insert(id, trimmed);
      return id;
    }
    if (existing.value() == trimmed)
      return id;
    ++id; // colision de hash entre dos WKT distintos: se busca el siguiente
  }
}

bool setSpatialReference(int crsId, OGRSpatialReference *srs)
{
  if (!srs)
    return false;

  const QString definition = crsDefinition(crsId);
  if (definition.isEmpty())
    return false;

  if (srs->SetFromUserInput(definition.toUtf8().constData()) != OGRERR_NONE)
    return false;

  srs->SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
  return true;
}

} // namespace minigis
