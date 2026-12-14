#pragma once

#include <QString>

class OGRSpatialReference;

namespace minigis
{

/**
 * SRC de destino de un id.
 *
 * MiniGIS trabaja con un `int` por SRC (es la clave de las cache de cuadro, del
 * almacen de geometrias y de los VRT). La mayoria son codigos EPSG, pero un
 * proyecto puede usar un SRS propio sin codigo (un WKT que PROJ no identifica);
 * para no caer a 4326 y perder la reproyeccion, ese WKT se registra aqui y se le
 * da un id sintetico estable. El id no se guarda en ningun archivo: el proyecto
 * conserva su WKT y se vuelve a registrar al abrirlo.
 *
 * El id es de la sesion (dos WKT que choquen en el hash reciben ids distintos
 * segun el orden en que se registran). Por eso NADA persistente debe indexarse
 * por el id: para una cache en disco se usa `crsCacheKey`, que sale de la
 * definicion.
 *
 * El id sintetico es siempre positivo (los `> 0` que distinguen "hay SRC" de
 * "desconocido" siguen valiendo) y mayor que cualquier EPSG real.
 */
constexpr int kSyntheticCrsBase = 1000000000;

/** True para un id de un WKT registrado. */
bool isSyntheticCrs(int crsId);

/** EPSG real del id, o 0 si es sintetico o desconocido (JSON y mensajes). */
int epsgOfCrs(int crsId);

/** Definicion que entiende PROJ: "EPSG:4326" o el WKT del id sintetico. */
QString crsDefinition(int crsId);

/**
 * Clave estable de un SRC para cache en disco (replicas de mosaico), calculada
 * de su DEFINICION. Vacia si no hay definicion. El id sintetico solo vive en la
 * sesion, asi que no interviene: dos SRC distintos nunca comparten clave y el
 * mismo SRC da la misma clave al reabrir el proyecto.
 */
QString crsCacheKey(const QString &definition);

/** Texto para el usuario: "EPSG:4326" o "SRC propio (sin codigo EPSG)". */
QString crsLabel(int crsId);

/** Registra un WKT sin codigo EPSG; devuelve un id estable para ese texto. */
int registerCustomCrs(const QString &wkt);

/**
 * Construye el SRS del id (EPSG o WKT registrado) con el orden de ejes
 * tradicional (x = este, y = norte). False si el id no se puede resolver.
 */
bool setSpatialReference(int crsId, OGRSpatialReference *srs);

} // namespace minigis
