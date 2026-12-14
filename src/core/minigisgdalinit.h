#pragma once

#include <QString>
#include <QStringList>

class OGRSpatialReference;

namespace minigis
{

/** Entorno GDAL/PROJ resuelto durante el arranque de la aplicacion. */
struct RuntimeInfo
{
  QString gdalVersion;
  QString projVersion;
  QString projDataDir;
  QString gdalDataDir;
  bool projDataFound = false;
  bool gdalDataFound = false;
  QStringList notes;

  /** Texto multilinea listo para --version o el dialogo "Acerca de". */
  QString summary() const;
};

/**
 * Registra todos los drivers de GDAL y localiza los directorios de datos
 * (proj.db y GDAL_DATA). Es idempotente: se puede llamar varias veces.
 *
 * Esta funcion debe ejecutarse antes de abrir cualquier capa.
 */
RuntimeInfo initializeGdal();

/** Ultimo mensaje de error emitido por GDAL (cadena vacia si no hubo). */
QString lastGdalError();

/** Limpia el ultimo error de GDAL antes de una operacion. */
void clearLastGdalError();

/** Nombres de los drivers de GDAL con capacidad vectorial, ordenados. */
QStringList vectorDriverNames();

/**
 * Codigo EPSG de un SRS, o 0 si no se puede resolver.
 *
 * Solo acepta la autoridad EPSG: `GetAuthorityCode(nullptr)` devuelve tambien el
 * codigo de una autoridad ajena (ESRI, IGNF) que PROJ no sabe importar, y usarlo
 * como si fuese EPSG dejaba las capas fuera de la vista sin decir por que. Si el
 * SRS no declara EPSG se intenta identificar a partir del WKT.
 */
int epsgCodeOf(const OGRSpatialReference &srs);

} // namespace minigis
