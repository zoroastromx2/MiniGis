/**
 * MiniGIS - punto de entrada.
 *
 * Modos de ejecucion (documentados tambien en --help):
 *   minigis [archivos...]                     interfaz grafica
 *   minigis --info [--json] --layer x.shp     informacion de las capas, sin ventana
 *   minigis --snapshot out.png --layer x.shp  render del mapa a PNG, sin ventana
 *   minigis --snapshot-window ui.png          captura de la interfaz completa
 *   minigis --check-layers -l x.gpkg          todas las capas del archivo y su grupo en el panel
 *   minigis --bench 40 --layer x.gpkg         mide cuadros de paneo/zoom (rendimiento)
 *   minigis --list-drivers                    drivers vectoriales de GDAL
 *   minigis --dlls                            DLLs cargadas y sus versiones
 *   minigis --project-info x.qgz              resume un proyecto de QGIS, sin ventana
 *   minigis --connections C.xml --info -l pg:dataware_FDAC/mgn_2025/tabla
 *                                             informa de una tabla PostGIS, sin ventana
 *
 * Contrato del ejecutable (lo usan scripts y las pruebas de CTest):
 *   0 exito | 1 uso incorrecto | 2 archivo no encontrado | 3 GDAL no pudo abrir
 *   4 no se pudo escribir la imagen | 5 no hay capas para renderizar
 *   6 el rendimiento medido no cumple el presupuesto de --bench-budget
 *   7 el proyecto de QGIS no se pudo abrir o guardar
 *   8 no se pudo conectar o autenticar con PostGIS
 */

#include <QApplication>
#include <QColor>
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QMouseEvent>
#include <QPainter>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSize>
#include <QStringList>
#include <QTextStream>

#include <QTemporaryDir>

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <vector>

#include <ogr_spatialref.h>

#ifdef Q_OS_WIN
// Se declara SetConsoleOutputCP a mano en lugar de incluir <windows.h>: ese
// encabezado declara una funcion GDI llamada Rectangle() que choca con
// minigis::Rectangle y rompe la compilacion de este archivo.
extern "C" __declspec(dllimport) int __stdcall SetConsoleOutputCP(unsigned int codePage);
namespace
{
constexpr unsigned int kUtf8CodePage = 65001;
}
#endif

#include "minigisgdalinit.h"
#include "minigisaboutdialog.h"
#include "minigisconnections.h"
#include "minigiscrs.h"
#include "minigisgeometrystore.h"
#include "minigisgridrenderer.h"
#include "minigisidentify.h"
#include "minigisidentifypanel.h"
#include "minigiskmlinspect.h"
#include "minigisgeoparquetinspect.h"
#include "minigislabeldialog.h"
#include "minigislayerpanel.h"
#include "minigismainwindow.h"
#include "minigismapcanvas.h"
#include "minigisloadprogressdialog.h"
#include "minigismosaiclayer.h"
#include "minigismosaicloader.h"
#include "minigismosaicreplica.h"
#include "minigispgcatalog.h"
#include "minigispgcheck.h"
#include "minigispgsource.h"
#include "minigispostgisdialog.h"
#include "minigisqgisproject.h"
#include "minigisrasterlayer.h"
#include "minigisrasterstyledialog.h"
#include "minigisrasterstyle.h"
#include "minigisrectangle.h"
#include "minigisruntimedlls.h"
#include "minigisshapefileindex.h"
#include "minigisstyle.h"
#include "minigisvectorlayer.h"

using namespace minigis;

namespace
{

enum ExitCode
{
  ExitOk = 0,
  ExitUsage = 1,
  ExitFileNotFound = 2,
  ExitOpenFailed = 3,
  ExitRenderFailed = 4,
  ExitNoLayers = 5,
  ExitBudgetExceeded = 6,
  ExitProjectFailed = 7,
  ExitConnectionFailed = 8
};

bool g_verbose = false;

// Se definen mas abajo, junto a los modos sin ventana.
std::shared_ptr<GeometryStore> buildGeometryStore(const std::shared_ptr<VectorLayer> &layer,
                                                  int destinationEpsg, qint64 *buildMs,
                                                  QString *modeName, QString *error);
QString storeModeName(const GeometryStore &store);
void attachGeometryStore(const std::shared_ptr<VectorLayer> &layer, int destinationEpsg, bool enabled);

/**
 * Opciones de etiquetado de la linea de comandos: permiten comprobar las
 * etiquetas sin abrir la interfaz (capturas y banco de pruebas).
 */
struct LabelOptions
{
  QStringList fields;
  double size = 10.0;
  bool enabled = true; // --no-labels las apaga todas
  bool halo = true;
  /** Tamano en unidades del mapa (si > 0, se usa el modo "unidades del mapa"). */
  double mapUnitsSize = 0.0;
  bool parsed = false;
};

void applyLabelOptions(const std::shared_ptr<VectorLayer> &layer, const LabelOptions &options);

/**
 * Opciones de raster de la linea de comandos. Permiten fijar el estiramiento,
 * las bandas y la opacidad sin abrir la interfaz (capturas y pruebas).
 */
struct RasterOptions
{
  bool stretchSet = false;
  RasterStyle::Stretch stretch = RasterStyle::Stretch::None;
  bool bandsSet = false;
  QVector<int> bands;
  bool opacitySet = false;
  int opacity = 100;
};

void applyRasterOptions(const std::shared_ptr<RasterLayer> &raster, const RasterOptions &options)
{
  if (!raster || (!options.stretchSet && !options.bandsSet && !options.opacitySet))
    return;

  RasterStyle style = raster->style();
  if (options.stretchSet)
    style.stretch = options.stretch;

  if (options.bandsSet && !options.bands.isEmpty())
  {
    style.bandMode = options.bands.size() == 1 ? RasterStyle::BandMode::Grayscale
                                               : RasterStyle::BandMode::Rgb;
    style.redBand = options.bands.at(0);
    style.greenBand = options.bands.size() > 1 ? options.bands.at(1) : options.bands.at(0);
    style.blueBand = options.bands.size() > 2 ? options.bands.at(2) : options.bands.at(0);
  }

  if (options.opacitySet)
    style.opacity = options.opacity;

  raster->setStyle(style);
}

QTextStream &stdOut()
{
  static QTextStream stream(stdout);
  return stream;
}

QTextStream &stdErr()
{
  static QTextStream stream(stderr);
  return stream;
}

void writeOut(const QString &text)
{
  stdOut() << text << Qt::endl;
}

void writeErr(const QString &text)
{
  stdErr() << text << Qt::endl;
}

void logVerbose(const QString &message)
{
  if (g_verbose)
    stdErr() << QStringLiteral("[minigis] ") << message << Qt::endl;
}

QString helpText(const QCommandLineParser &parser)
{
  return parser.helpText()
         + QStringLiteral("\nEjemplos:\n"
                          "  minigis                                   abre la interfaz vacia\n"
                          "  minigis data/sample/shapefiles/cities.shp abre un shapefile al arrancar\n"
                          "  minigis --info --layer cities.shp         resume la capa (sin ventana)\n"
                          "  minigis --info --json --layer c.shp       el mismo resumen en JSON\n"
                          "  minigis --snapshot mapa.png -l c.shp      renderiza el mapa a PNG\n"
                          "  minigis --snapshot-window ui.png -l c.shp captura tambien la interfaz\n"
                          "  minigis --snapshot m.png -l capa.tif -l c.shp raster debajo del vectorial\n"
                          "  minigis --check-raster -l a.tif -l b.tif  comprueba el dibujado raster\n"
                          "  minigis --check-grid                     contrato de la grilla del mapa\n"
                          "  minigis --check-layers -l capa.gpkg      todas las capas del archivo, en el panel\n"
                          "  minigis --identify-at -3.70,40.41 -l c.shp  identifica el elemento en x,y\n"
                          "  minigis --check-identify -l p.shp -l c.shp -l o.tif  contrato de Identificar\n"
                          "  minigis --project-info --json p.qgz    resume un proyecto QGIS (sin ventana)\n"
                          "  minigis --connections C.xml -l pg:dataware_FDAC/mgn_2025/tabla  capa PostGIS\n"
                          "  minigis --check-pg -l pg:dataware_FDAC/mgn_2025  inventario del esquema\n"
                          "  minigis --check-geoparquet -l capa.parquet   comprueba que se lee entero\n"
                          "  minigis --dlls                            DLLs cargadas y sus versiones\n"
                          "\nRendimiento (sin ventana):\n"
                          "  minigis --bench 40 -l capa.gpkg                 mide 40 cuadros de paneo/zoom\n"
                          "  minigis --bench 40 --bench-scenario zoom -l c.gpkg\n"
                          "  minigis --bench 40 -l c.gpkg --renderer legacy  compara con el motor clasico\n"
                          "  minigis --bench 40 -l c.gpkg --bench-budget 33 --json | jq .quality\n"
                          "  minigis --bench 24 -l pg:dataware_FDAC/mgn_2025/tabla --pg-no-index\n"
                          "\nCodigos de salida:\n"
                          "  0 exito            1 uso incorrecto       2 archivo no encontrado\n"
                          "  3 GDAL no pudo abrir la capa             4 no se pudo escribir la imagen\n"
                          "  5 no hay capas que renderizar            6 presupuesto de --bench-budget superado\n"
                          "  7 el proyecto QGIS no se pudo abrir o guardar\n"
                          "  8 no se pudo conectar o autenticar con PostGIS\n");
}

QString versionText()
{
  const RuntimeInfo info = initializeGdal();

  return QStringLiteral("MiniGIS %1\n"
                        "Qt           : %2\n"
                        "GDAL         : %3\n"
                        "PROJ         : %4\n"
                        "Compilador   : %5 %6\n"
                        "Configuracion: %7\n"
                        "%8")
    .arg(QString::fromUtf8(MINIGIS_VERSION),
         QString::fromUtf8(qVersion()),
         info.gdalVersion,
         info.projVersion,
         QString::fromUtf8(MINIGIS_COMPILER_ID),
         QString::fromUtf8(MINIGIS_COMPILER_VERSION),
         QString::fromUtf8(MINIGIS_BUILD_TYPE),
         info.summary());
}

QString layerInfoText(const VectorLayer &layer)
{
  QStringList fields;
  for (const VectorLayer::FieldInfo &field : layer.fields())
    fields << QStringLiteral("%1 (%2)").arg(field.name, field.typeName);

  QStringList lines;
  lines << QStringLiteral("Capa        : %1").arg(layer.name());
  if (layer.isPostgis())
  {
    const PgSource &source = layer.postgisSource();
    const PgConnection &connection = layer.postgisConnection();
    lines << QStringLiteral("Conexión    : %1 (%2:%3/%4, %5)")
               .arg(source.connection, connection.server, QString::number(connection.port),
                    connection.database, connection.user);
    lines << QStringLiteral("Tabla       : %1.%2").arg(source.schema, source.table);
  }
  else
  {
    lines << QStringLiteral("Archivo     : %1").arg(QDir::toNativeSeparators(layer.sourcePath()));
  }

  // Solo se informa de la posicion cuando el archivo tiene varias capas: en un
  // shapefile la linea sobraria.
  if (layer.layerCount() > 1)
  {
    lines << QStringLiteral("Posicion    : capa %1 de %2 de «%3»")
               .arg(layer.layerIndex() + 1)
               .arg(layer.layerCount())
               .arg(layer.containerName());
  }

  lines << QStringLiteral("Driver      : %1").arg(layer.driverName());
  // En capas sin tipo declarado (KML) el nombre propio ya dice lo que hay
  // ("Poligono", "Mixta"): anadir "(Desconocido)" solo confunde.
  if (Style::kindName(layer.geometryKind()) == QStringLiteral("Desconocido"))
    lines << QStringLiteral("Geometria   : %1").arg(layer.geometryTypeName());
  else
    lines << QStringLiteral("Geometria   : %1 (%2)")
                 .arg(layer.geometryTypeName(), Style::kindName(layer.geometryKind()));
  lines << QStringLiteral("Elementos   : %1").arg(layer.featureCount());
  lines << QStringLiteral("Extension   : %1").arg(layer.extent().toString());
  lines << QStringLiteral("SRC         : %1").arg(layer.crsDescription());
  lines << QStringLiteral("Campos      : %1")
             .arg(fields.isEmpty() ? QStringLiteral("(sin campos)") : fields.join(QStringLiteral(", ")));

  return lines.join(QLatin1Char('\n'));
}

QJsonObject layerInfoJson(const VectorLayer &layer)
{
  QJsonObject object;
  object.insert(QStringLiteral("type"), QStringLiteral("vector"));
  object.insert(QStringLiteral("name"), layer.name());
  object.insert(QStringLiteral("source"), layer.sourcePath());
  if (layer.isPostgis())
  {
    const PgSource &source = layer.postgisSource();
    const PgConnection &connection = layer.postgisConnection();
    QJsonObject connectionObject;
    connectionObject.insert(QStringLiteral("name"), source.connection);
    connectionObject.insert(QStringLiteral("server"), connection.server);
    connectionObject.insert(QStringLiteral("port"), connection.port);
    connectionObject.insert(QStringLiteral("database"), connection.database);
    connectionObject.insert(QStringLiteral("user"), connection.user);
    object.insert(QStringLiteral("connection"), connectionObject);
    object.insert(QStringLiteral("schema"), source.schema);
    object.insert(QStringLiteral("table"), source.table);
  }
  object.insert(QStringLiteral("container"), layer.containerName());
  object.insert(QStringLiteral("layerIndex"), layer.layerIndex());
  object.insert(QStringLiteral("layerCount"), layer.layerCount());
  object.insert(QStringLiteral("driver"), layer.driverName());
  object.insert(QStringLiteral("geometryType"), layer.geometryTypeName());
  object.insert(QStringLiteral("geometryKind"), Style::kindName(layer.geometryKind()));
  object.insert(QStringLiteral("features"), static_cast<double>(layer.featureCount()));

  const Rectangle extent = layer.extent();
  QJsonArray extentArray;
  extentArray.append(extent.xMin());
  extentArray.append(extent.yMin());
  extentArray.append(extent.xMax());
  extentArray.append(extent.yMax());
  object.insert(QStringLiteral("extent"), extentArray);

  QJsonObject crs;
  crs.insert(QStringLiteral("description"), layer.crsDescription());
  crs.insert(QStringLiteral("epsg"), layer.crsEpsg());
  crs.insert(QStringLiteral("assumed"), layer.hasAssumedSrs());
  object.insert(QStringLiteral("crs"), crs);

  QJsonArray fields;
  for (const VectorLayer::FieldInfo &field : layer.fields())
  {
    QJsonObject fieldObject;
    fieldObject.insert(QStringLiteral("name"), field.name);
    fieldObject.insert(QStringLiteral("type"), field.typeName);
    fieldObject.insert(QStringLiteral("width"), field.width);
    fields.append(fieldObject);
  }
  object.insert(QStringLiteral("fields"), fields);

  return object;
}

QString rasterInfoText(const RasterLayer &layer)
{
  QStringList lines;
  lines << QStringLiteral("Capa        : %1").arg(layer.name());
  lines << QStringLiteral("Archivo     : %1").arg(QDir::toNativeSeparators(layer.sourcePath()));
  lines << QStringLiteral("Driver      : %1").arg(layer.driverName());
  lines << QStringLiteral("Tipo        : Raster (%1)")
             .arg(layer.bandCount() == 1 ? QStringLiteral("1 banda")
                                         : QStringLiteral("%1 bandas").arg(layer.bandCount()));
  lines << QStringLiteral("Tamano      : %1 x %2 pixeles").arg(layer.width()).arg(layer.height());

  QStringList bandTexts;
  QStringList noDataTexts;
  QStringList paletteTexts;
  for (int i = 1; i <= layer.bandCount(); ++i)
  {
    const RasterLayer::BandInfo &info = layer.bands().at(i - 1);
    bandTexts << QStringLiteral("%1: %2 (%3)").arg(i).arg(info.typeName, info.colorName);
    if (info.hasNoData)
      noDataTexts << QStringLiteral("%1 (banda %2)").arg(QString::number(info.noData), QString::number(i));
    if (info.colorCount > 0)
      paletteTexts << QStringLiteral("%1 colores (banda %2)").arg(info.colorCount).arg(i);
  }

  lines << QStringLiteral("Bandas      : %1").arg(bandTexts.join(QStringLiteral(", ")));
  lines << QStringLiteral("Extension   : %1").arg(layer.extent().toString());
  lines << QStringLiteral("SRC         : %1").arg(layer.crsDescription());
  lines << QStringLiteral("NoData      : %1")
             .arg(noDataTexts.isEmpty() ? QStringLiteral("(sin NoData)") : noDataTexts.join(QStringLiteral(", ")));

  if (!paletteTexts.isEmpty())
    lines << QStringLiteral("Paleta      : %1").arg(paletteTexts.join(QStringLiteral(", ")));

  const QVector<int> factors = layer.overviewFactors();
  QStringList factorTexts;
  for (int factor : factors)
    factorTexts << QString::number(factor);
  lines << QStringLiteral("Overviews   : %1")
             .arg(factors.isEmpty() ? QStringLiteral("no") : factorTexts.join(QStringLiteral(", ")));

  return lines.join(QLatin1Char('\n'));
}

QJsonObject rasterInfoJson(const RasterLayer &layer)
{
  QJsonObject object;
  object.insert(QStringLiteral("type"), QStringLiteral("raster"));
  object.insert(QStringLiteral("name"), layer.name());
  object.insert(QStringLiteral("source"), layer.sourcePath());
  object.insert(QStringLiteral("driver"), layer.driverName());
  object.insert(QStringLiteral("width"), layer.width());
  object.insert(QStringLiteral("height"), layer.height());

  QJsonArray bands;
  QJsonArray noDataValues;
  for (int i = 1; i <= layer.bandCount(); ++i)
  {
    const RasterLayer::BandInfo &info = layer.bands().at(i - 1);

    QJsonObject bandObject;
    bandObject.insert(QStringLiteral("index"), i);
    bandObject.insert(QStringLiteral("type"), info.typeName);
    bandObject.insert(QStringLiteral("color"), info.colorName);
    if (info.hasNoData)
      bandObject.insert(QStringLiteral("nodata"), info.noData);
    else
      bandObject.insert(QStringLiteral("nodata"), QJsonValue::Null);
    bands.append(bandObject);

    if (info.hasNoData)
      noDataValues.append(info.noData);
    else
      noDataValues.append(QJsonValue::Null);
  }
  object.insert(QStringLiteral("bands"), bands);
  object.insert(QStringLiteral("nodata"), noDataValues);

  const Rectangle extent = layer.extent();
  QJsonArray extentArray;
  extentArray.append(extent.xMin());
  extentArray.append(extent.yMin());
  extentArray.append(extent.xMax());
  extentArray.append(extent.yMax());
  object.insert(QStringLiteral("extent"), extentArray);

  QJsonObject crs;
  crs.insert(QStringLiteral("description"), layer.crsDescription());
  crs.insert(QStringLiteral("epsg"), layer.crsEpsg());
  object.insert(QStringLiteral("crs"), crs);
  object.insert(QStringLiteral("epsg"), layer.crsEpsg());

  QJsonArray overviews;
  for (int factor : layer.overviewFactors())
    overviews.append(factor);
  object.insert(QStringLiteral("overviews"), overviews);

  return object;
}

bool parseSize(const QString &text, QSize *size)
{
  const QStringList parts = text.split(QRegularExpression(QStringLiteral("[xX]")), Qt::SkipEmptyParts);
  if (parts.size() != 2)
    return false;

  bool widthOk = false;
  bool heightOk = false;
  const int width = parts.at(0).trimmed().toInt(&widthOk);
  const int height = parts.at(1).trimmed().toInt(&heightOk);
  if (!widthOk || !heightOk || width < 16 || height < 16)
    return false;

  size->setWidth(width);
  size->setHeight(height);
  return true;
}

bool parseExtent(const QString &text, Rectangle *extent)
{
  const QStringList parts = text.split(QRegularExpression(QStringLiteral("[,\\s]+")), Qt::SkipEmptyParts);
  if (parts.size() != 4)
    return false;

  double values[4] = {0.0, 0.0, 0.0, 0.0};
  for (int i = 0; i < 4; ++i)
  {
    bool ok = false;
    values[i] = parts.at(i).toDouble(&ok);
    if (!ok)
      return false;
  }

  *extent = Rectangle(values[0], values[1], values[2], values[3]);
  return true;
}

bool parseEpsg(const QString &text, int *epsg)
{
  QString cleaned = text.trimmed();
  cleaned.remove(QRegularExpression(QStringLiteral("^[Ee][Pp][Ss][Gg][: ]*")));

  bool ok = false;
  const int value = cleaned.toInt(&ok);
  if (!ok || value <= 0)
    return false;

  *epsg = value;
  return true;
}

/** Coordenadas de un clic: "x,y" en el SRC de destino. */
bool parsePoint(const QString &text, QPointF *point)
{
  const QStringList parts = text.split(QRegularExpression(QStringLiteral("[,\\s]+")), Qt::SkipEmptyParts);
  if (parts.size() != 2)
    return false;

  bool xOk = false;
  bool yOk = false;
  const double x = parts.at(0).trimmed().toDouble(&xOk);
  const double y = parts.at(1).trimmed().toDouble(&yOk);
  if (!xOk || !yOk)
    return false;

  *point = QPointF(x, y);
  return true;
}

/**
 * True si la fuente se puede abrir: una URI pg: no se comprueba en disco (la
 * valida el driver al conectar) y una ruta si.
 */
bool sourceExists(const QString &path)
{
  return PgSource::looksLike(path) || QFileInfo::exists(path);
}

/**
 * Codigo de salida para un fallo de PostGIS. El catalogo cuenta como archivo no
 * encontrado (2); conexion, autenticacion y nombre desconocido, como 8; el resto
 * (esquema o tabla inexistente, driver) como 3.
 */
int exitCodeForPgFailure(PgFailure failure)
{
  switch (failure)
  {
    case PgFailure::Catalog:
      return ExitFileNotFound;
    case PgFailure::UnknownConnection:
    case PgFailure::Connection:
    case PgFailure::Authentication:
      return ExitConnectionFailed;
    case PgFailure::None:
    case PgFailure::MissingObject:
    case PgFailure::DriverMissing:
    case PgFailure::Other:
      break;
  }
  return ExitOpenFailed;
}

/** Une las capas de --layer y de los argumentos posicionales, sin repetir. */
QStringList collectLayerPaths(const QCommandLineParser &parser){
  QStringList paths;

  auto append = [&paths](const QString &path) {
    const QString trimmed = path.trimmed();
    if (trimmed.isEmpty())
      return;
    if (!paths.contains(trimmed))
      paths << trimmed;
  };

  for (const QString &path : parser.values(QStringLiteral("layer")))
    append(path);
  for (const QString &path : parser.positionalArguments())
    append(path);

  return paths;
}

/** Proyectos (.qgz/.qgs) indicados en --layer o en los argumentos posicionales. */
QStringList collectProjectPaths(const QCommandLineParser &parser)
{
  QStringList paths;
  auto append = [&paths](const QString &path) {
    const QString trimmed = path.trimmed();
    if (trimmed.isEmpty())
      return;
    if (QgisProject::isProjectPath(trimmed) && !paths.contains(trimmed))
      paths << trimmed;
  };

  for (const QString &path : parser.values(QStringLiteral("layer")))
    append(path);
  for (const QString &path : parser.positionalArguments())
    append(path);

  return paths;
}

/**
 * Rutas de un archivo de lista (--layer-list): una por linea, con # o ; para
 * comentarios. Las relativas se resuelven contra la carpeta del archivo.
 *
 * Existe porque 508 opciones -l superan el limite de 32767 caracteres de la
 * linea de comandos de Windows: sin esto, la puerta de rendimiento con la
 * cobertura real no se puede ejecutar (el proceso ni arranca).
 */
QStringList readLayerList(const QString &listPath, QString *error)
{
  *error = QString();

  QFile file(listPath);
  if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
  {
    *error = QStringLiteral("No se pudo abrir la lista de capas «%1». Comprueba la ruta.")
               .arg(QDir::toNativeSeparators(listPath));
    return {};
  }

  const QDir baseDir = QFileInfo(listPath).absoluteDir();
  QStringList paths;
  int lineNumber = 0;

  while (!file.atEnd())
  {
    ++lineNumber;
    QString line = QString::fromUtf8(file.readLine()).trimmed();
    if (line.isEmpty() || line.startsWith(QLatin1Char('#')) || line.startsWith(QLatin1Char(';')))
      continue;

    if (line.size() >= 2 && line.startsWith(QLatin1Char('"')) && line.endsWith(QLatin1Char('"')))
      line = line.mid(1, line.size() - 2).trimmed();

    const bool pgSource = PgSource::looksLike(line);
    QString resolved = line;
    if (!pgSource && !QFileInfo(line).isAbsolute())
      resolved = baseDir.absoluteFilePath(line);

    // Una lista es una declaracion explicita: si una ruta no existe se dice cual
    // y en que linea, antes de que un modo se limite a saltarsela.
    if (!pgSource && !QFileInfo::exists(resolved))
    {
      *error = QStringLiteral("No existe el archivo de la linea %1 de la lista: %2")
                 .arg(lineNumber)
                 .arg(QDir::toNativeSeparators(resolved));
      return {};
    }

    if (!paths.contains(resolved))
      paths << resolved;
  }

  return paths;
}

/** Redondeo de las cifras del JSON, para que la salida sea estable. */
double roundedForJson(double value)
{
  return std::round(value * 10000.0) / 10000.0;
}

QString colorText(const QColor &color)
{
  return color.name(QColor::HexRgb);
}

QString stretchName(RasterStyle::Stretch stretch)
{
  switch (stretch)
  {
    case RasterStyle::Stretch::MinMax:
      return QStringLiteral("minmax");
    case RasterStyle::Stretch::PercentClip:
      return QStringLiteral("percentclip");
    case RasterStyle::Stretch::None:
      break;
  }
  return QStringLiteral("none");
}

QJsonObject styleJson(const Style &style)
{
  QJsonObject object;
  object.insert(QStringLiteral("fillColor"), colorText(style.fillColor));
  object.insert(QStringLiteral("strokeColor"), colorText(style.strokeColor));
  object.insert(QStringLiteral("strokeWidth"), roundedForJson(style.strokeWidth));
  object.insert(QStringLiteral("pointSize"), roundedForJson(style.pointSize));
  object.insert(QStringLiteral("opacity"), style.opacity);
  object.insert(QStringLiteral("fillEnabled"), style.fillEnabled);
  return object;
}

QJsonObject labelJson(const LabelStyle &style)
{
  QJsonObject object;
  object.insert(QStringLiteral("enabled"), style.enabled);
  QJsonArray fields;
  for (const QString &field : style.fields)
    fields.append(field);
  object.insert(QStringLiteral("fields"), fields);
  object.insert(QStringLiteral("fontSize"), roundedForJson(style.fontSize));
  object.insert(QStringLiteral("color"), colorText(style.color));
  object.insert(QStringLiteral("haloWidth"), roundedForJson(style.haloWidth));
  object.insert(QStringLiteral("minimumScale"), roundedForJson(style.minimumScale));
  object.insert(QStringLiteral("maximumScale"), roundedForJson(style.maximumScale));
  return object;
}

QJsonObject rasterJson(const RasterStyle &style)
{
  QJsonObject object;
  QJsonArray bands;
  if (style.bandMode == RasterStyle::BandMode::Grayscale)
  {
    bands.append(style.redBand);
  }
  else
  {
    bands.append(style.redBand);
    bands.append(style.greenBand);
    bands.append(style.blueBand);
  }
  object.insert(QStringLiteral("bands"), bands);
  object.insert(QStringLiteral("opacity"), style.opacity);
  object.insert(QStringLiteral("stretch"), stretchName(style.stretch));
  return object;
}

QJsonObject projectInfoJson(const QgisProject &project)
{
  QJsonObject root;

  QJsonObject projectObject;
  projectObject.insert(QStringLiteral("path"), QDir::toNativeSeparators(project.path()));
  projectObject.insert(QStringLiteral("container"), project.isCompressed() ? QStringLiteral("qgz") : QStringLiteral("qgs"));
  projectObject.insert(QStringLiteral("crsEpsg"), project.crsEpsg());
  // Un SRC propio (WKT sin EPSG) se dibuja con un id sintetico interno; al JSON
  // solo sale lo que un script puede usar: el EPSG, o 0 si no lo hay.
  projectObject.insert(QStringLiteral("canvasEpsg"), epsgOfCrs(project.canvasEpsg()));
  projectObject.insert(QStringLiteral("layerCount"), project.declaredLayerCount());
  projectObject.insert(QStringLiteral("available"), static_cast<int>(project.layers().size()));
  if (project.hasExtent())
  {
    QJsonObject extent;
    extent.insert(QStringLiteral("xmin"), project.extent().xMin());
    extent.insert(QStringLiteral("ymin"), project.extent().yMin());
    extent.insert(QStringLiteral("xmax"), project.extent().xMax());
    extent.insert(QStringLiteral("ymax"), project.extent().yMax());
    projectObject.insert(QStringLiteral("extent"), extent);
    projectObject.insert(QStringLiteral("extentEpsg"), epsgOfCrs(project.extentEpsg()));
  }
  root.insert(QStringLiteral("project"), projectObject);

  QJsonArray layers;
  for (const ProjectLayer &layer : project.layers())
  {
    QJsonObject object;
    object.insert(QStringLiteral("id"), layer.id);
    object.insert(QStringLiteral("name"), layer.name);
    object.insert(QStringLiteral("type"), layer.type == ProjectLayer::Type::Raster ? QStringLiteral("raster")
                                                                                    : QStringLiteral("vector"));
    object.insert(QStringLiteral("visible"), layer.visible);
    object.insert(QStringLiteral("datasource"), layer.datasource);
    object.insert(QStringLiteral("sourcePath"), QDir::toNativeSeparators(layer.sourcePath));
    object.insert(QStringLiteral("layerName"), layer.layerName);
    object.insert(QStringLiteral("styleRepresentable"), layer.styleRepresentable);
    object.insert(QStringLiteral("labelsRepresentable"), layer.labelsRepresentable);

    if (layer.type == ProjectLayer::Type::Raster)
    {
      object.insert(QStringLiteral("raster"), rasterJson(layer.raster));
    }
    else
    {
      object.insert(QStringLiteral("style"), styleJson(layer.style));
      object.insert(QStringLiteral("labels"), labelJson(layer.labels));
    }
    layers.append(object);
  }
  root.insert(QStringLiteral("layers"), layers);

  QJsonArray unavailable;
  for (const UnavailableProjectLayer &layer : project.unavailableLayers())
  {
    QJsonObject object;
    object.insert(QStringLiteral("id"), layer.id);
    object.insert(QStringLiteral("name"), layer.name);
    object.insert(QStringLiteral("reason"), layer.reason);
    unavailable.append(object);
  }
  root.insert(QStringLiteral("unavailable"), unavailable);

  return root;
}

QString projectInfoText(const QgisProject &project)
{
  QStringList lines;
  lines << QStringLiteral("Proyecto   : %1 (%2)").arg(QDir::toNativeSeparators(project.path()),
                                                      project.isCompressed() ? QStringLiteral("comprimido")
                                                                             : QStringLiteral("XML plano"));
  if (project.crsEpsg() > 0)
    lines << QStringLiteral("SRC        : EPSG:%1").arg(project.crsEpsg());
  else
    lines << QStringLiteral("SRC        : personalizado (sin codigo EPSG); se dibuja en %1")
                 .arg(crsLabel(project.canvasEpsg()));
  if (project.hasExtent())
  {
    lines << QStringLiteral("Extension  : %1, %2, %3, %4 (%5)")
               .arg(QString::number(project.extent().xMin(), 'f', 2),
                    QString::number(project.extent().yMin(), 'f', 2),
                    QString::number(project.extent().xMax(), 'f', 2),
                    QString::number(project.extent().yMax(), 'f', 2),
                    crsLabel(project.extentEpsg()));
  }
  lines << QStringLiteral("Capas      : %1 declaradas, %2 disponibles")
             .arg(project.declaredLayerCount())
             .arg(project.layers().size());

  for (const ProjectLayer &layer : project.layers())
  {
    const QString kind = layer.type == ProjectLayer::Type::Raster ? QStringLiteral("raster") : QStringLiteral("vector");
    lines << QStringLiteral("  [%1] %2 (%3, simbologia %4)")
               .arg(kind, layer.name, layer.visible ? QStringLiteral("visible") : QStringLiteral("oculta"),
                    layer.styleRepresentable ? QStringLiteral("OK") : QStringLiteral("conservada"));
    lines << QStringLiteral("      archivo: %1").arg(QDir::toNativeSeparators(layer.sourcePath));
    if (layer.type == ProjectLayer::Type::Raster)
    {
      lines << QStringLiteral("      raster: opacidad %1%, contraste %2")
                 .arg(layer.raster.opacity)
                 .arg(stretchName(layer.raster.stretch));
    }
    else
    {
      lines << QStringLiteral("      estilo: relleno %1, contorno %2, grosor %3 px, opacidad %4%")
                 .arg(colorText(layer.style.fillColor), colorText(layer.style.strokeColor),
                      QString::number(layer.style.strokeWidth, 'f', 2))
                 .arg(layer.style.opacity);
      if (layer.labels.enabled)
      {
        lines << QStringLiteral("      etiquetas: %1 (%2 pt)")
                   .arg(layer.labels.fields.join(layer.labels.separator),
                        QString::number(layer.labels.fontSize, 'g', 3));
      }
      else
      {
        lines << QStringLiteral("      etiquetas: sin etiquetas");
      }
    }
  }

  if (!project.unavailableLayers().isEmpty())
  {
    lines << QStringLiteral("No disponibles:");
    for (const UnavailableProjectLayer &layer : project.unavailableLayers())
      lines << QStringLiteral("  %1: %2").arg(layer.name, layer.reason);
  }

  return lines.join(QLatin1Char('\n'));
}

/** Comprime una extension alrededor de su centro (factor < 1 acerca). */
Rectangle scaledExtent(const Rectangle &extent, double factor)
{
  const double halfWidth = extent.width() * factor / 2.0;
  const double halfHeight = extent.height() * factor / 2.0;
  return Rectangle(extent.centerX() - halfWidth, extent.centerY() - halfHeight,
                   extent.centerX() + halfWidth, extent.centerY() + halfHeight);
}

/** Desplaza una extension una fraccion de su tamano. */
Rectangle shiftedExtent(const Rectangle &extent, double ratioX, double ratioY)
{
  const double dx = extent.width() * ratioX;
  const double dy = extent.height() * ratioY;
  return Rectangle(extent.xMin() + dx, extent.yMin() + dy, extent.xMax() + dx, extent.yMax() + dy);
}

/**
 * Siguiente extension de la tanda de medida. El paneo va y viene (el centro
 * vuelve cada dos cuadros) y el zoom alterna acercar y alejar, de modo que todos
 * los cuadros se dibujan sobre datos y la medida es comparable entre motores.
 */
Rectangle nextBenchExtent(const Rectangle &current, const QString &scenario, int frame)
{
  if (!current.isValid())
    return current;

  const bool towards = (frame % 2) == 0;
  const double panRatio = towards ? 0.06 : -0.06;
  const double zoomFactor = towards ? 1.10 : (1.0 / 1.10);

  if (scenario == QStringLiteral("zoom"))
    return scaledExtent(current, zoomFactor);

  if (scenario == QStringLiteral("pan"))
    return shiftedExtent(current, panRatio, panRatio * 0.5);

  // Mixto: dos paneos por cada zoom, el patron real de uso del mapa.
  if ((frame % 3) == 2)
    return scaledExtent(current, zoomFactor);

  return shiftedExtent(current, panRatio, panRatio * 0.5);
}

struct BenchSamples
{
  std::vector<qint64> milliseconds;

  void add(qint64 value) { milliseconds.push_back(value); }

  qint64 percentile(double fraction) const
  {
    if (milliseconds.empty())
      return 0;

    std::vector<qint64> sorted = milliseconds;
    std::sort(sorted.begin(), sorted.end());
    const double position = fraction * static_cast<double>(sorted.size() - 1);
    const size_t index = static_cast<size_t>(position + 0.5);
    return sorted[std::min(index, sorted.size() - 1)];
  }

  qint64 minimum() const { return percentile(0.0); }
  qint64 median() const { return percentile(0.5); }
  qint64 p90() const { return percentile(0.9); }
  qint64 maximum() const { return percentile(1.0); }

  double framesPerSecond() const
  {
    const qint64 value = median();
    return value > 0 ? 1000.0 / static_cast<double>(value) : 0.0;
  }
};

QJsonObject timingsJson(const BenchSamples &samples)
{
  QJsonObject object;
  object.insert(QStringLiteral("frames"), static_cast<int>(samples.milliseconds.size()));
  object.insert(QStringLiteral("min_ms"), static_cast<double>(samples.minimum()));
  object.insert(QStringLiteral("median_ms"), static_cast<double>(samples.median()));
  object.insert(QStringLiteral("p90_ms"), static_cast<double>(samples.p90()));
  object.insert(QStringLiteral("max_ms"), static_cast<double>(samples.maximum()));
  object.insert(QStringLiteral("fps_median"), samples.framesPerSecond());
  return object;
}

QString timingsText(const BenchSamples &samples)
{
  return QStringLiteral("min %1 | mediana %2 | p90 %3 | max %4 ms  (%5 fps)")
    .arg(samples.minimum())
    .arg(samples.median())
    .arg(samples.p90())
    .arg(samples.maximum())
    .arg(QString::number(samples.framesPerSecond(), 'f', 1));
}

/** Peticion del modo --bench, ya validada. */
struct BenchRequest
{
  QStringList layerPaths;
  QSize size {1200, 800};
  int frames = 30;
  QString scenario = QStringLiteral("mixed");
  int destinationEpsg = 4326;
  Rectangle extent;
  qint64 maxFeatures = 0;
  QString renderer = QStringLiteral("auto");
  LabelOptions labels;
  qint64 vertexBudget = 600000;
  qint64 readBudget = 40000;
  qint64 budgetMs = 0;
  bool spatialFilter = false;
  bool asJson = false;
  /** Con --layer-list los raster se miden como UN mosaico (no como N capas). */
  bool rasterMosaic = false;
  /** Con --pg-no-index: no construir almacen para fuentes pg: (tablas enormes). */
  bool pgNoIndex = false;
};

/**
 * Banco de pruebas de rendimiento del lienzo.
 *
 * Mide, para cada cuadro, el coste de un renderizado de calidad y el del cuadro
 * de borrador que se usa durante la interaccion. Con --bench-budget el comando
 * falla (codigo 6) si el p90 de la calidad supera el presupuesto, de modo que se
 * puede usar como puerta de regresion en CI.
 */
int runBenchmark(const BenchRequest &request)
{
  const bool useStore = (request.renderer != QStringLiteral("legacy"));

  MapCanvas canvas;
  canvas.setDestinationEpsg(request.destinationEpsg);
  canvas.setMaximumFeaturesPerLayer(request.maxFeatures);
  canvas.setVertexBudget(request.vertexBudget);
  canvas.setReadBudget(request.readBudget);
  canvas.setRendererBackend(useStore ? MapCanvas::RendererBackend::Fast
                                     : MapCanvas::RendererBackend::Legacy);
  canvas.setUseSpatialFilter(request.spatialFilter);
  canvas.resize(request.size);

  QStringList layerNames;
  bool envelopeMode = false;
  bool storeBuilt = false;
  qint64 storeBuildMs = 0;
  qint64 storeVertices = 0;
  qint64 storeBytes = 0;
  qint64 storeFeatures = 0;
  qint64 storeReadMs = 0;
  qint64 storeIndexMs = 0;
  qint64 storeLevelsMs = 0;

  int opened = 0;
  int rasterLayers = 0;
  std::shared_ptr<RasterMosaic> benchMosaic;
  for (const QString &path : request.layerPaths)
  {
    if (!sourceExists(path))
    {
      writeErr(QStringLiteral("No existe el archivo: %1").arg(QDir::toNativeSeparators(path)));
      return ExitFileNotFound;
    }

    // Un archivo con varias capas se mide entero: el coste del mapa es el de
    // todas sus capas, no solo el de la primera.
    Error listError;
    PgFailure listFailure = PgFailure::None;
    const QStringList names = VectorLayer::layerNames(path, &listError, &listFailure);
    if (names.isEmpty())
    {
      if (PgSource::looksLike(path))
      {
        if (!listError.isEmpty())
          writeErr(listError.toText());
        return listFailure == PgFailure::None ? ExitOpenFailed : exitCodeForPgFailure(listFailure);
      }

      Error rasterError;
      const std::shared_ptr<RasterLayer> raster = RasterLayer::open(path, &rasterError);
      if (!raster)
      {
        writeErr(listError.toText());
        return ExitOpenFailed;
      }

      if (request.rasterMosaic)
      {
        if (!benchMosaic)
          benchMosaic = RasterMosaic::create(request.destinationEpsg);

        Error mosaicError;
        if (!benchMosaic->addTile(raster, &mosaicError))
        {
          writeErr(mosaicError.toText());
          return ExitOpenFailed;
        }

        layerNames << raster->name();
        ++opened;
        continue;
      }

      canvas.addRasterLayer(raster, opened == 0);
      layerNames << raster->name();
      ++rasterLayers;
      ++opened;
      logVerbose(QStringLiteral("raster de medida: %1 (%2x%3, %4 bandas)")
                   .arg(raster->name())
                   .arg(raster->width())
                   .arg(raster->height())
                   .arg(raster->bandCount()));
      continue;
    }
    for (int layerIndex = 0; layerIndex < names.size(); ++layerIndex)
    {
      Error layerError;
      PgFailure layerFailure = PgFailure::None;
      const std::shared_ptr<VectorLayer> layer =
        VectorLayer::open(path, layerIndex, &layerError, &layerFailure);
      if (!layer)
      {
        writeErr(layerError.toText());
        return layerFailure == PgFailure::None ? ExitOpenFailed
                                               : exitCodeForPgFailure(layerFailure);
      }

      // Una tabla PostGIS enorme puede no caber en el almacen: con
      // --pg-no-index se mide el camino de dibujo bajo demanda.
      const bool layerStore = useStore && !(request.pgNoIndex && layer->isPostgis());
      if (layerStore)
      {
        storeBuilt = true;
        QString storeError;
        QString modeName;
        qint64 layerBuildMs = 0;
        const std::shared_ptr<GeometryStore> store =
          buildGeometryStore(layer, request.destinationEpsg, &layerBuildMs, &modeName, &storeError);
        storeBuildMs += layerBuildMs;

        if (store)
        {
          const GeometryStore::Stats stats = store->stats();
          storeFeatures += stats.features;
          storeVertices += stats.vertices;
          storeBytes += stats.bytes;
          storeReadMs += stats.readMs;
          storeIndexMs += stats.indexMs;
          storeLevelsMs += stats.levelsMs;
          if (stats.mode == GeometryStore::Mode::Envelopes)
            envelopeMode = true;
          layer->setGeometryStore(store);
          logVerbose(QStringLiteral("almacen de «%1» (%9): %2 elementos, %3 vertices, %4 MB, niveles %5 "
                                    "(lectura %6 ms, indice %7 ms, detalle %8 ms)")
                       .arg(layer->name())
                       .arg(stats.features)
                       .arg(stats.vertices)
                       .arg(QString::number(static_cast<double>(stats.bytes) / (1024.0 * 1024.0), 'f', 1))
                       .arg(stats.cachedLevels)
                       .arg(stats.readMs)
                       .arg(stats.indexMs)
                       .arg(stats.levelsMs)
                       .arg(modeName));
        }
        else
        {
          writeErr(QStringLiteral("Aviso: no se pudo indexar «%1»: %2 (se usara la lectura directa).")
                     .arg(QDir::toNativeSeparators(path), storeError));
        }
      }

      applyLabelOptions(layer, request.labels);

      layerNames << layer->name();
      canvas.addLayer(layer, opened == 0);
      ++opened;
    }
  }

  if (opened == 0)
  {
    writeErr(QStringLiteral("No hay capas que medir: indica una con --layer <archivo>."));
    return ExitNoLayers;
  }

  if (benchMosaic)
  {
    canvas.addMosaic(benchMosaic, true);
    ++rasterLayers;
    logVerbose(QStringLiteral("mosaico de medida: %1 hojas en un solo grupo")
                 .arg(benchMosaic->tileCount()));
  }

  canvas.setExtent(request.extent.isValid() ? request.extent : canvas.layersExtent());
  logVerbose(QStringLiteral("extension de medida: %1").arg(canvas.extent().toString()));

  const QSize draftSize(std::max(1, request.size.width() / 2), std::max(1, request.size.height() / 2));

  BenchSamples quality;
  BenchSamples draft;

  Rectangle extent = canvas.extent();
  FastMapRenderer::FrameStats lastStats;
  qint64 queryMs = 0;
  qint64 pathMs = 0;
  qint64 paintMs = 0;
  qint64 readFeatures = 0;
  qint64 skippedFeatures = 0;
  qint64 rasterBytesLast = 0;
  qint64 rasterPixelsLast = 0;
  qint64 rasterBytesTotal = 0;

  for (int frame = 0; frame < request.frames; ++frame)
  {
    extent = nextBenchExtent(extent, request.scenario, frame);
    canvas.setExtent(extent);

    QElapsedTimer timer;
    timer.start();
    const QImage image = canvas.renderToImage(request.size, false);
    quality.add(timer.elapsed());
    lastStats = canvas.fastFrameStats();
    queryMs += lastStats.queryMs;
    pathMs += lastStats.pathMs;
    paintMs += lastStats.paintMs;
    readFeatures += lastStats.readFeatures;
    skippedFeatures += lastStats.skippedFeatures;

    const RasterRenderer::FrameStats rasterFrame = canvas.rasterFrameStats();
    rasterBytesLast = rasterFrame.bytesRead;
    rasterPixelsLast = rasterFrame.pixelsDrawn;
    rasterBytesTotal += rasterFrame.bytesRead;

    if (image.isNull())
    {
      writeErr(QStringLiteral("El renderizado devolvio una imagen nula."));
      return ExitRenderFailed;
    }

    if (g_verbose)
    {
      logVerbose(QStringLiteral("cuadro %1: calidad %2 ms (consulta %3, trazados %4, pintado %5; "
                                "%6 candidatos, %7 vertices, nivel %8) | borrador %9 ms")
                   .arg(frame)
                   .arg(quality.milliseconds.back())
                   .arg(lastStats.queryMs)
                   .arg(lastStats.pathMs)
                   .arg(lastStats.paintMs)
                   .arg(lastStats.candidateFeatures)
                   .arg(lastStats.drawnVertices)
                   .arg(lastStats.level)
                   .arg(0));
    }

    timer.restart();
    canvas.renderToImage(draftSize, true);
    const qint64 draftMs = timer.elapsed();
    draft.add(draftMs);

    if (g_verbose)
      logVerbose(QStringLiteral("  borrador de ese cuadro: %1 ms").arg(draftMs));
  }

  const qint64 frames = std::max(1, request.frames);

  const bool budgetExceeded = (request.budgetMs > 0) && (quality.p90() > request.budgetMs);

  if (request.asJson)
  {
    QJsonObject root;
    root.insert(QStringLiteral("renderer"), request.renderer);
    root.insert(QStringLiteral("scenario"), request.scenario);
    root.insert(QStringLiteral("size"), QStringLiteral("%1x%2").arg(request.size.width()).arg(request.size.height()));
    root.insert(QStringLiteral("layers"), QJsonArray::fromStringList(layerNames));
    root.insert(QStringLiteral("quality"), timingsJson(quality));
    root.insert(QStringLiteral("draft"), timingsJson(draft));

    QJsonObject store;
    store.insert(QStringLiteral("build_ms"), static_cast<double>(storeBuildMs));
    store.insert(QStringLiteral("read_ms"), static_cast<double>(storeReadMs));
    store.insert(QStringLiteral("index_ms"), static_cast<double>(storeIndexMs));
    store.insert(QStringLiteral("levels_ms"), static_cast<double>(storeLevelsMs));
    store.insert(QStringLiteral("features"), static_cast<double>(storeFeatures));
    store.insert(QStringLiteral("vertices"), static_cast<double>(storeVertices));
    store.insert(QStringLiteral("bytes"), static_cast<double>(storeBytes));
    store.insert(QStringLiteral("candidates_last_frame"), static_cast<double>(lastStats.candidateFeatures));
    store.insert(QStringLiteral("drawn_features_last_frame"), static_cast<double>(lastStats.drawnFeatures));
    store.insert(QStringLiteral("drawn_vertices_last_frame"), static_cast<double>(lastStats.drawnVertices));
    store.insert(QStringLiteral("level_last_frame"), lastStats.level);
    store.insert(QStringLiteral("mode"), storeBuilt
                                           ? (envelopeMode ? QStringLiteral("envelopes")
                                                           : QStringLiteral("memory"))
                                           : QStringLiteral("none"));
    store.insert(QStringLiteral("read_total"), static_cast<double>(readFeatures));
    store.insert(QStringLiteral("skipped_total"), static_cast<double>(skippedFeatures));
    store.insert(QStringLiteral("read_last_frame"), static_cast<double>(lastStats.readFeatures));
    root.insert(QStringLiteral("store"), store);

    QJsonObject raster;
    raster.insert(QStringLiteral("layers"), rasterLayers);
    raster.insert(QStringLiteral("bytes_read_last_frame"), static_cast<double>(rasterBytesLast));
    raster.insert(QStringLiteral("pixels_last_frame"), static_cast<double>(rasterPixelsLast));
    raster.insert(QStringLiteral("bytes_read_total"), static_cast<double>(rasterBytesTotal));
    root.insert(QStringLiteral("raster"), raster);

    QJsonObject phases;
    phases.insert(QStringLiteral("query_ms_per_frame"), static_cast<double>(queryMs) / static_cast<double>(frames));
    phases.insert(QStringLiteral("path_ms_per_frame"), static_cast<double>(pathMs) / static_cast<double>(frames));
    phases.insert(QStringLiteral("paint_ms_per_frame"), static_cast<double>(paintMs) / static_cast<double>(frames));
    root.insert(QStringLiteral("phases"), phases);

    root.insert(QStringLiteral("budget_ms"), static_cast<double>(request.budgetMs));
    root.insert(QStringLiteral("budget_ok"), !budgetExceeded);

    writeOut(QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented)).trimmed());
  }
  else
  {
    writeOut(QStringLiteral("Motor      : %1%2")
               .arg(useStore ? QStringLiteral("acelerado (almacen indexado + R-tree)") : QStringLiteral("clasico (lectura directa de la capa)"),
                    request.renderer == QStringLiteral("auto") ? QStringLiteral("") : QStringLiteral(" [--renderer %1]").arg(request.renderer)));
    writeOut(QStringLiteral("Escenario  : %1, %2 cuadros, %3x%4")
               .arg(request.scenario)
               .arg(request.frames)
               .arg(request.size.width())
               .arg(request.size.height()));
    writeOut(QStringLiteral("Capas      : %1").arg(layerNames.join(QStringLiteral(", "))));

    if (useStore && storeFeatures > 0)
    {
      writeOut(QStringLiteral("Almacen    : %1 elementos, %2 vertices, %3 MB, indice en %4 ms")
                 .arg(storeFeatures)
                 .arg(storeVertices)
                 .arg(QString::number(static_cast<double>(storeBytes) / (1024.0 * 1024.0), 'f', 1))
                 .arg(storeBuildMs));
    }

    if (envelopeMode)
    {
      writeOut(QStringLiteral("Muestreo   : %1 geometrias leidas del archivo en %2 cuadros, "
                              "%3 elementos omitidos por presupuesto")
                 .arg(readFeatures)
                 .arg(frames)
                 .arg(skippedFeatures));
    }

    writeOut(QStringLiteral("Cuadro calidad : %1").arg(timingsText(quality)));
    writeOut(QStringLiteral("Cuadro borrador: %1").arg(timingsText(draft)));

    if (useStore)
    {
      writeOut(QStringLiteral("Ultimo cuadro  : %1 candidatos de %2 elementos, %3 dibujados, %4 vertices, nivel de detalle %5")
                 .arg(lastStats.candidateFeatures)
                 .arg(lastStats.totalFeatures)
                 .arg(lastStats.drawnFeatures)
                 .arg(lastStats.drawnVertices)
                 .arg(lastStats.level));
      writeOut(QStringLiteral("Reparto/cuadro : consulta %1 ms | construccion de trazados %2 ms | pintado %3 ms")
                 .arg(queryMs / frames)
                 .arg(pathMs / frames)
                 .arg(paintMs / frames));
    }

    if (request.budgetMs > 0)
    {
      writeOut(QStringLiteral("Presupuesto    : %1 ms de p90 -> %2")
                 .arg(request.budgetMs)
                 .arg(budgetExceeded ? QStringLiteral("SUPERADO") : QStringLiteral("cumplido")));
    }
  }

  return budgetExceeded ? ExitBudgetExceeded : ExitOk;
}

QString storeModeName(const GeometryStore &store)
{
  return store.mode() == GeometryStore::Mode::Envelopes ? QStringLiteral("envolventes")
                                                        : QStringLiteral("memoria");
}


/** Aplica las opciones de etiqueta a una capa recien abierta. */
void applyLabelOptions(const std::shared_ptr<VectorLayer> &layer, const LabelOptions &options)
{
  if (!layer || !options.parsed)
    return;

  LabelStyle style = layer->labelStyle();
  style.enabled = options.enabled && !options.fields.isEmpty();
  style.fields = options.fields;
  style.fontSize = options.mapUnitsSize > 0.0 ? options.mapUnitsSize : options.size;
  style.sizeMode = options.mapUnitsSize > 0.0 ? LabelStyle::SizeMode::MapUnits
                                              : LabelStyle::SizeMode::Screen;
  style.haloEnabled = options.halo;
  layer->setLabelStyle(style);

  logVerbose(QStringLiteral("etiquetas de «%1»: %2").arg(layer->name(), style.summary()));
}

/**
 * Diagnostico del indice de envolventes (`--index-shp`).
 *
 * Ademas de medir el recorrido del .shp, comprueba que las envolventes leidas
 * del archivo corresponden al mismo elemento que devuelve el FID de OGR: si el
 * indice se desalineara, el mapa dibujaria geometrias que no estan donde toca, y
 * ese fallo seria muy dificil de ver a ojo.
 */
int inspectShapefileIndex(const QString &path, bool asJson)
{
  if (!ShapefileIndex::supports(QStringLiteral("ESRI Shapefile"), path))
  {
    writeErr(QStringLiteral("«%1» no es un .shp de disco indexable.").arg(QDir::toNativeSeparators(path)));
    return ExitUsage;
  }

  ShapefileIndex::Stats stats;
  std::vector<ShapefileIndex::Entry> entries;

  writeErr(QStringLiteral("[minigis] recorriendo «%1»...").arg(QDir::toNativeSeparators(path)));

  QString error;
  if (!ShapefileIndex::scan(path, entries, stats, nullptr, &error))
  {
    writeErr(error);
    return ExitOpenFailed;
  }

  // Verificacion: la envolvente del indice debe coincidir con la de GDAL.
  Error openError;
  const std::shared_ptr<VectorLayer> layer = VectorLayer::open(path, &openError);
  if (!layer)
  {
    writeErr(openError.toText());
    return ExitOpenFailed;
  }

  const qint64 featureCount = layer->featureCount();
  int checked = 0;
  int mismatches = 0;
  double worstDelta = 0.0;

  const qint64 samples[] = {0, 1, 2, featureCount / 4, featureCount / 2, (featureCount * 3) / 4,
                            featureCount - 2, featureCount - 1};

  for (const qint64 row : samples)
  {
    if (row < 0 || row >= static_cast<qint64>(entries.size()))
      continue;

    const Rectangle envelope = layer->featureEnvelope(row);
    if (!envelope.isValid())
      continue;

    const ShapefileIndex::Entry &entry = entries[static_cast<size_t>(row)];
    const double delta = std::max(std::max(std::abs(entry.minX - envelope.xMin()), std::abs(entry.minY - envelope.yMin())),
                                  std::max(std::abs(entry.maxX - envelope.xMax()), std::abs(entry.maxY - envelope.yMax())));

    worstDelta = std::max(worstDelta, delta);
    ++checked;
    if (delta > 1e-6)
      ++mismatches;
  }

  // Verificacion 2: los atributos deben seguir leyendose DESPUES de indexar la
  // capa. Construir el almacen ignora temporalmente todos los campos (para no
  // leer un DBF de gigabytes); si esa restauracion se saltara algun camino de
  // error, la tabla de atributos mostraria "(nulo)" en todas las filas. Es un
  // fallo real que sufrio nz-building-outlines, asi que se comprueba aqui.
  qint64 attributeRows = 0;
  qint64 attributeEmpty = 0;
  QString sampleValue;

  if (!layer->fields().isEmpty() && featureCount > 0)
  {
    qint64 storeBuildMs = 0;
    QString modeName;
    QString storeError;
    const std::shared_ptr<GeometryStore> store = buildGeometryStore(layer, 4326, &storeBuildMs, &modeName, &storeError);
    (void)store;

    const qint64 rows[] = {0, featureCount / 2, featureCount - 1};
    for (const qint64 row : rows)
    {
      if (row < 0 || row >= featureCount)
        continue;

      const QVector<QString> values = layer->fieldValues(row);
      ++attributeRows;

      bool empty = true;
      for (int i = 0; i < values.size(); ++i)
      {
        if (!values[i].isEmpty())
        {
          empty = false;
          if (sampleValue.isEmpty() && i < layer->fields().size())
            sampleValue = QStringLiteral("%1=%2").arg(layer->fields()[i].name, values[i]);
        }
      }

      if (empty)
        ++attributeEmpty;
    }

    // Ademas de las tres filas de muestreo se comprueba un bloque contiguo desde
    // la primera: es lo que se ve al abrir la tabla de atributos y donde se noto
    // el fallo (todas las filas en "(nulo)").
    const qint64 blockRows = std::min<qint64>(256, featureCount);
    for (qint64 row = 0; row < blockRows; ++row)
    {
      const QVector<QString> values = layer->fieldValues(row);
      ++attributeRows;

      bool empty = true;
      for (const QString &value : values)
      {
        if (!value.isEmpty())
        {
          empty = false;
          break;
        }
      }

      if (empty)
        ++attributeEmpty;
    }
  }

  if (asJson)
  {
    QJsonObject root;
    root.insert(QStringLiteral("records"), static_cast<double>(stats.records));
    root.insert(QStringLiteral("nullShapes"), static_cast<double>(stats.nullShapes));
    root.insert(QStringLiteral("unsupported"), static_cast<double>(stats.unsupported));
    root.insert(QStringLiteral("shapeType"), stats.shapeType);
    root.insert(QStringLiteral("bytes"), static_cast<double>(stats.bytes));
    root.insert(QStringLiteral("scanMs"), static_cast<double>(stats.scanMs));
    root.insert(QStringLiteral("envelopeBytes"),
                static_cast<double>(entries.size() * (4 * sizeof(double) + 2 * sizeof(uint32_t))));
    root.insert(QStringLiteral("layerFeatures"), static_cast<double>(featureCount));
    root.insert(QStringLiteral("checked"), checked);
    root.insert(QStringLiteral("mismatches"), mismatches);
    root.insert(QStringLiteral("worstDelta"), worstDelta);
    root.insert(QStringLiteral("attributeRows"), static_cast<double>(attributeRows));
    root.insert(QStringLiteral("attributeEmpty"), static_cast<double>(attributeEmpty));
    root.insert(QStringLiteral("sampleValue"), sampleValue);
    writeOut(QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented)).trimmed());
  }
  else
  {
    writeOut(QStringLiteral("Elementos indexados : %1").arg(stats.records));
    writeOut(QStringLiteral("Elementos de la capa: %1").arg(featureCount));
    writeOut(QStringLiteral("Formas vacias      : %1   no soportadas: %2   tipo de forma: %3")
               .arg(stats.nullShapes)
               .arg(stats.unsupported)
               .arg(stats.shapeType));
    writeOut(QStringLiteral("Recorrido          : %1 MB en %2 ms")
               .arg(QString::number(static_cast<double>(stats.bytes) / (1024.0 * 1024.0), 'f', 1))
               .arg(stats.scanMs));
    writeOut(QStringLiteral("Memoria del indice : %1 MB")
               .arg(QString::number(static_cast<double>(entries.size() * (4 * sizeof(double) + 2 * sizeof(uint32_t)))
                                      / (1024.0 * 1024.0), 'f', 1)));
    writeOut(QStringLiteral("Verificacion       : %1 elementos comparados con GDAL, %2 discrepancias, "
                            "diferencia maxima %3")
               .arg(checked)
               .arg(mismatches)
               .arg(worstDelta));
    writeOut(QStringLiteral("Atributos tras indexar: %1 de %2 filas de prueba vacias  (muestra: %3)")
               .arg(attributeEmpty)
               .arg(attributeRows)
               .arg(sampleValue.isEmpty() ? QStringLiteral("(sin valores)") : sampleValue));
  }

  return (mismatches == 0 && attributeEmpty == 0) ? ExitOk : ExitRenderFailed;
}

/**
 * Construye el almacen de una capa: primero la geometria completa en memoria y,
 * si no cabe (millones de elementos), el indice de solo envolventes con lectura
 * de geometria bajo demanda. Devuelve nullptr solo si ninguna de las dos cosas es
 * posible, con el motivo en `error`.
 */
std::shared_ptr<GeometryStore> buildGeometryStore(const std::shared_ptr<VectorLayer> &layer,
                                                  int destinationEpsg, qint64 *buildMs,
                                                  QString *modeName, QString *error)
{
  if (!layer)
    return {};

  GeometryStore::Options options;

  QElapsedTimer timer;
  timer.start();

  QString memoryError;
  std::shared_ptr<GeometryStore> store =
    GeometryStore::buildFromLayer(*layer, destinationEpsg, options, nullptr, &memoryError);

  if (!store)
  {
    QString envelopeError;
    store = GeometryStore::buildEnvelopeIndex(*layer, destinationEpsg, options, nullptr, &envelopeError);
    if (!store && error)
      *error = QStringLiteral("%1\nIndice de envolventes: %2").arg(memoryError, envelopeError);
  }
  else if (error)
  {
    *error = memoryError;
  }

  if (buildMs)
    *buildMs = timer.elapsed();

  if (modeName && store)
    *modeName = storeModeName(*store);

  return store;
}

/**
 * Cuenta los pixeles que difieren de forma VISIBLE entre dos cuadros.
 *
 * Comparar bit a bit es demasiado estricto para el camino de borrador: el
 * suavizado de los marcadores puede variar en una unidad de canal por redondeo de
 * coma flotante entre dos renderizados identicos en apariencia. Lo que hay que
 * detectar es una costura (contenido desplazado), que produce miles de pixeles con
 * diferencias grandes, asi que se cuentan solo los que superan `tolerance` en
 * algun canal.
 */
qint64 countVisibleDifferences(const QImage &left, const QImage &right, int tolerance,
                               QString *firstDifference = nullptr)
{
  if (left.size() != right.size() || left.isNull())
    return -1;

  qint64 differences = 0;
  for (int y = 0; y < left.height(); ++y)
  {
    const QRgb *leftRow = reinterpret_cast<const QRgb *>(left.constScanLine(y));
    const QRgb *rightRow = reinterpret_cast<const QRgb *>(right.constScanLine(y));
    for (int x = 0; x < left.width(); ++x)
    {
      const int dr = std::abs(qRed(leftRow[x]) - qRed(rightRow[x]));
      const int dg = std::abs(qGreen(leftRow[x]) - qGreen(rightRow[x]));
      const int db = std::abs(qBlue(leftRow[x]) - qBlue(rightRow[x]));
      if (std::max(dr, std::max(dg, db)) > tolerance)
      {
        ++differences;
        if (firstDifference && differences <= 3)
        {
          *firstDifference += QStringLiteral("(%1,%2) ").arg(x).arg(y);
        }
      }
    }
  }

  return differences;
}

/** Cuenta los pixeles que no son del color de fondo del lienzo. */
qint64 countPaintedPixels(const QImage &image)
{
  const QRgb background = qRgb(248, 248, 244);
  qint64 painted = 0;

  for (int y = 0; y < image.height(); ++y)
  {
    const QRgb *row = reinterpret_cast<const QRgb *>(image.constScanLine(y));
    for (int x = 0; x < image.width(); ++x)
    {
      if ((row[x] & 0x00FFFFFF) != (background & 0x00FFFFFF))
        ++painted;
    }
  }

  return painted;
}

/**
 * Comprueba las etiquetas (`--check-labels`).
 *
 * La mayor parte de las comprobaciones se hacen sobre las ESTADISTICAS del
 * etiquetado (cuantas etiquetas se colocan, cuantas se descartan y por que) en
 * lugar de sobre los pixeles: asi la prueba mide la semantica de cada opcion
 * —campo, rango de escala, distancia minima, repeticiones, tamano minimo— y
 * funciona igual en cualquier plataforma. Las comprobaciones de pixeles solo se
 * ejecutan si la plataforma dibuja texto, porque un motor de fuente sin contornos
 * (la plataforma sin ventana) no pinta ningun glifo.
 */
int checkLabels(const QStringList &layerPaths, const QSize &size, bool asJson)
{
  if (layerPaths.isEmpty())
  {
    writeErr(QStringLiteral("Se necesita una capa: minigis --check-labels -l capa.shp"));
    return ExitUsage;
  }

  const QString path = layerPaths.first();
  if (!QFileInfo::exists(path))
  {
    writeErr(QStringLiteral("No existe el archivo: %1").arg(QDir::toNativeSeparators(path)));
    return ExitFileNotFound;
  }

  Error error;
  const std::shared_ptr<VectorLayer> layer = VectorLayer::open(path, &error);
  if (!layer)
  {
    writeErr(error.toText());
    return ExitOpenFailed;
  }

  attachGeometryStore(layer, 4326, true);

  MapCanvas canvas;
  canvas.setDestinationEpsg(4326);
  canvas.resize(size);
  canvas.addLayer(layer, true);

  bool ok = true;
  int executed = 0;
  int omitted = 0;
  const auto check = [&ok, &executed](const QString &name, bool passed, const QString &detail) {
    ++executed;
    writeOut(QStringLiteral("%1 %2%3")
               .arg(passed ? QStringLiteral("OK  ") : QStringLiteral("FALLO"))
               .arg(name, detail.isEmpty() ? QString() : QStringLiteral(" — ") + detail));
    if (!passed)
      ok = false;
  };
  const auto omit = [&omitted](const QString &name, const QString &why) {
    ++omitted;
    writeOut(QStringLiteral("OMITE %1 — %2").arg(name, why));
  };

  // Campos de la capa, para elegir dos que existan y uno que no.
  QStringList fieldNames;
  for (const VectorLayer::FieldInfo &field : layer->fields())
    fieldNames << field.name;

  if (fieldNames.size() < 2)
  {
    writeErr(QStringLiteral("La capa necesita al menos dos campos para esta prueba; tiene %1.")
               .arg(fieldNames.size()));
    return ExitRenderFailed;
  }

  const QString firstField = fieldNames.value(0);
  const QString secondField = fieldNames.value(1);

  /** Dibuja con la configuracion indicada y devuelve las estadisticas y la imagen. */
  const auto render = [&](const LabelStyle &style, bool labelsVisible, QImage *image) {
    layer->setLabelStyle(style);
    canvas.setLabelsVisible(labelsVisible);
    canvas.refreshMap();
    const QImage frame = canvas.renderToImage(size, false);
    if (image)
      *image = frame;
    return canvas.labelFrameStats();
  };

  LabelStyle base;
  base.enabled = true;
  base.fields = QStringList {firstField};
  base.fontSize = 12.0;

  const QImage withoutLabels = canvas.renderToImage(size, false);

  // 1) Con un campo valido se etiqueta cada elemento visible.
  LabelStyle style = base;
  LabelRenderer::FrameStats stats = render(style, true, nullptr);
  check(QStringLiteral("se etiqueta un elemento por campo y elemento visible"), stats.placed > 0,
        QStringLiteral("%1 etiquetas colocadas con el campo «%2»").arg(stats.placed).arg(firstField));

  // 2) Un campo que no existe no dibuja nada (y no lee atributos de mas).
  style = base;
  style.fields = QStringList {QStringLiteral("campo_que_no_existe_xyz")};
  stats = render(style, true, nullptr);
  check(QStringLiteral("un campo inexistente no etiqueta nada"), stats.placed == 0,
        QStringLiteral("%1 etiquetas").arg(stats.placed));

  // 3) Dos campos se combinan con el separador elegido.
  style = base;
  style.fields = QStringList {firstField, secondField};
  style.separator = QStringLiteral(" | ");
  stats = render(style, true, nullptr);
  const qint64 twoFieldPlaced = stats.placed;
  check(QStringLiteral("se pueden combinar varios campos"), twoFieldPlaced > 0,
        QStringLiteral("%1 etiquetas con «%2 | %3»").arg(twoFieldPlaced).arg(firstField, secondField));

  // 4) El interruptor global apaga todas las etiquetas.
  stats = render(base, false, nullptr);
  check(QStringLiteral("el interruptor global apaga las etiquetas"), stats.placed == 0,
        QStringLiteral("%1 etiquetas").arg(stats.placed));

  // 5) Fuera del rango de escala no se etiqueta: es lo que permite que las
  //    etiquetas aparezcan solo al acercarse.
  style = base;
  style.minimumScale = canvas.mapUnitsPerPixel() * 0.5; // "mas alejado" que la mitad de la actual
  stats = render(style, true, nullptr);
  check(QStringLiteral("fuera del rango de escala no se etiqueta"), stats.placed == 0,
        QStringLiteral("%1 etiquetas con la escala actual fuera del rango").arg(stats.placed));

  // 5b) Y dentro del rango si se etiqueta.
  style = base;
  style.maximumScale = canvas.mapUnitsPerPixel() * 0.5; // "mas cercano" solo a partir de la mitad
  stats = render(style, true, nullptr);
  check(QStringLiteral("dentro del rango de escala si se etiqueta"), stats.placed > 0,
        QStringLiteral("%1 etiquetas").arg(stats.placed));

  // 6) Una distancia minima grande reduce el numero de etiquetas (evita solapes).
  style = base;
  style.minimumDistance = 3000.0; // mas ancha que el lienzo: solo cabe una
  stats = render(style, true, nullptr);
  const qint64 farApartPlaced = stats.placed;
  check(QStringLiteral("la distancia minima descarta etiquetas que se solapan"),
        farApartPlaced < twoFieldPlaced || stats.skippedCollision > 0,
        QStringLiteral("%1 colocadas, %2 descartadas por solape").arg(farApartPlaced).arg(stats.skippedCollision));

  // 7) El tamano minimo del elemento evita etiquetar lo que no se ve.
  style = base;
  style.minimumFeatureSize = 100000.0;
  stats = render(style, true, nullptr);
  check(QStringLiteral("el tamano minimo del elemento descarta elementos diminutos"),
        stats.placed == 0 && stats.skippedSmall > 0,
        QStringLiteral("%1 colocadas, %2 por tamano").arg(stats.placed).arg(stats.skippedSmall));

  // 8) El limite de etiquetas acota el trabajo del cuadro.
  style = base;
  style.maximumLabels = 1;
  stats = render(style, true, nullptr);
  check(QStringLiteral("el limite de etiquetas acota el dibujado"), stats.placed <= 1,
        QStringLiteral("%1 etiqueta con limite 1").arg(stats.placed));

  // 9) El descarte de textos repetidos se nota en una capa con valores repetidos.
  LabelStyle duplicateStyle = base;
  duplicateStyle.fields = QStringList {secondField};
  duplicateStyle.discardDuplicates = true;
  const qint64 uniquePlaced = render(duplicateStyle, true, nullptr).placed;

  duplicateStyle.discardDuplicates = false;
  const qint64 repeatedPlaced = render(duplicateStyle, true, nullptr).placed;
  check(QStringLiteral("el descarte de textos repetidos reduce las etiquetas"),
        uniquePlaced <= repeatedPlaced, QStringLiteral("%1 sin repetir frente a %2 repitiendo")
                                           .arg(uniquePlaced)
                                           .arg(repeatedPlaced));

  // 10) El tamano en unidades del mapa se interpreta A LA ESCALA ACTUAL: el mismo
  //     tamano aparente debe dar el mismo resultado que en puntos de pantalla. Si no
  //     coincidiera, el numero significaria otra cosa y el texto saldria enorme (que
  //     es el fallo que se vio en uso real: manchas negras en lugar de letras).
  {
    QFont font;
    font.setPointSizeF(base.fontSize);
    const double pixelHeight = QFontMetricsF(font).height();

    LabelStyle mapUnits = base;
    mapUnits.sizeMode = LabelStyle::SizeMode::MapUnits;
    mapUnits.fontSize = pixelHeight * canvas.mapUnitsPerPixel();
    const LabelRenderer::FrameStats mapStats = render(mapUnits, true, nullptr);

    check(QStringLiteral("el tamano en unidades del mapa equivale al de pantalla"), mapStats.placed > 0,
          QStringLiteral("%1 etiquetas con %2 u.m. (≈ %3 px) frente a %4 con %5 pt")
            .arg(mapStats.placed)
            .arg(mapUnits.fontSize, 0, 'g', 4)
            .arg(pixelHeight, 0, 'f', 1)
            .arg(twoFieldPlaced)
            .arg(base.fontSize));
  }

  // 11) Un tamano desproporcionado se recorta: por encima del limite el texto deja de
  //     leerse y se ve como manchas, asi que se limita en lugar de dibujarlo.
  {
    LabelStyle absurd = base;
    absurd.sizeMode = LabelStyle::SizeMode::MapUnits;
    absurd.fontSize = 1.0e6; // con cualquier escala real, miles de pixeles
    const LabelRenderer::FrameStats absurdStats = render(absurd, true, nullptr);

    check(QStringLiteral("un tamano desproporcionado se recorta en lugar de dibujar manchas"),
          absurdStats.sizeClamped > 0,
          QStringLiteral("%1 etiquetas con el tamano recortado").arg(absurdStats.sizeClamped));
  }

  // 12) Los textos se cachean entre cuadros: al segundo cuadro no se vuelve a leer
  //     el atributo de cada elemento (si no, desplazar el mapa releeria la capa).
  layer->setLabelStyle(base);
  canvas.refreshMap();
  canvas.renderToImage(size, false);
  const LabelRenderer::FrameStats first = canvas.labelFrameStats();
  canvas.renderToImage(size, false);
  const LabelRenderer::FrameStats second = canvas.labelFrameStats();
  check(QStringLiteral("los textos se cachean entre cuadros"),
        second.cacheHits > 0 && second.valueReads <= first.valueReads,
        QStringLiteral("%1 lecturas y %2 aciertos de cache en el segundo cuadro")
          .arg(second.valueReads)
          .arg(second.cacheHits));

  // --- Comprobaciones de pixeles: solo si la plataforma dibuja texto ---------
  {
    QImage probe(64, 24, QImage::Format_ARGB32_Premultiplied);
    probe.fill(Qt::white);
    QImage probeAfter = probe;
    {
      QPainter probePainter(&probeAfter);
      probePainter.setPen(Qt::black);
      probePainter.drawText(QPointF(2, 16), QStringLiteral("W"));
    }

    // Se compara antes y despues: contar pixeles "pintados" no serviria, porque el
    // fondo blanco de la sonda ya difiere del color de fondo del lienzo.
    if (countVisibleDifferences(probe, probeAfter, 8) == 0)
    {
      omit(QStringLiteral("las etiquetas anaden tinta al mapa"),
           QStringLiteral("esta plataforma no dibuja texto (motor de fuente sin contornos)"));
      omit(QStringLiteral("una fuente mayor dibuja mas tinta"),
           QStringLiteral("esta plataforma no dibuja texto"));
      omit(QStringLiteral("el halo cambia el dibujado del texto"),
           QStringLiteral("esta plataforma no dibuja texto"));
      omit(QStringLiteral("el paneo con etiquetas coincide con el redibujado"),
           QStringLiteral("esta plataforma no dibuja texto"));
    }
    else
    {
      // La tinta que anaden las etiquetas se mide como DIFERENCIA respecto al mapa
      // sin etiquetas: contar pixeles pintados no sirve, porque el texto cae sobre
      // poligonos ya pintados y no cambiaria la cuenta.
      QImage labelled;
      render(base, true, &labelled);
      const qint64 addedByLabels = countVisibleDifferences(labelled, withoutLabels, 8);
      check(QStringLiteral("las etiquetas anaden tinta al mapa"), addedByLabels > 0,
            QStringLiteral("%1 pixeles pintados por las etiquetas").arg(addedByLabels));

      LabelStyle big = base;
      big.fontSize = base.fontSize * 2.5;
      QImage bigImage;
      render(big, true, &bigImage);
      const qint64 addedByBig = countVisibleDifferences(bigImage, withoutLabels, 8);
      check(QStringLiteral("una fuente mayor dibuja mas tinta"), addedByBig > addedByLabels,
            QStringLiteral("%1 pixeles con %2 pt frente a %3 con %4 pt")
              .arg(addedByBig)
              .arg(big.fontSize)
              .arg(addedByLabels)
              .arg(base.fontSize));

      LabelStyle noHalo = base;
      noHalo.haloEnabled = false;
      QImage noHaloImage;
      render(noHalo, true, &noHaloImage);
      const qint64 withHalo = countVisibleDifferences(labelled, noHaloImage, 8);
      check(QStringLiteral("el halo cambia el dibujado del texto"), withHalo > 0,
            QStringLiteral("%1 pixeles distintos entre halo y sin halo").arg(withHalo));

      // El invariante del lienzo, ahora con etiquetas: los textos se dibujan
      // encima del cuadro reutilizado y no deben quedar duplicados ni desplazados.
      layer->setLabelStyle(base);
      canvas.setLabelsVisible(true);
      canvas.refreshMap();
      canvas.renderToImage(size, false);

      const double unitsPerPixel = canvas.mapUnitsPerPixel();
      const Rectangle extent = canvas.extent();
      canvas.setExtent(Rectangle(extent.xMin() + 7.0 * unitsPerPixel, extent.yMin(),
                                 extent.xMax() + 7.0 * unitsPerPixel, extent.yMax()));
      const QImage reused = canvas.renderToImage(size, false);

      canvas.refreshMap();
      const QImage full = canvas.renderToImage(size, false);

      const qint64 differences = countVisibleDifferences(reused, full, 8);
      check(QStringLiteral("el paneo con etiquetas coincide con el redibujado"), differences == 0,
            QStringLiteral("%1 pixeles distintos").arg(differences));
    }
  }

  // 13) El limite de etiquetas y la cache de textos son POR CAPA. Se usa la misma
  //     capa dos veces (dos entradas en el lienzo): con limite 1 cada una debe
  //     colocar la suya y la segunda pasada debe salir de la cache. Antes el
  //     contador no se reiniciaba (la segunda capa se quedaba sin etiquetas) y la
  //     cache se vaciaba al cambiar de capa (se releian los atributos cada cuadro).
  {
    MapCanvas pairCanvas;
    pairCanvas.setDestinationEpsg(4326);
    pairCanvas.resize(size);
    pairCanvas.addLayer(layer, true, true);
    pairCanvas.addLayer(layer, false, true);

    LabelStyle pairStyle = base;
    pairStyle.maximumLabels = 1;
    pairStyle.minimumDistance = 0.0;
    pairStyle.discardDuplicates = false;
    layer->setLabelStyle(pairStyle);
    pairCanvas.refreshMap();

    pairCanvas.renderToImage(size, false);
    const LabelRenderer::FrameStats pairFirst = pairCanvas.labelFrameStats();
    check(QStringLiteral("el limite de etiquetas es por capa"),
          pairFirst.layers == 2 && pairFirst.placed == 2,
          QStringLiteral("%1 etiquetas en %2 capas con limite 1").arg(pairFirst.placed).arg(pairFirst.layers));

    pairCanvas.renderToImage(size, false);
    const LabelRenderer::FrameStats pairSecond = pairCanvas.labelFrameStats();
    check(QStringLiteral("la cache de textos sobrevive al cambiar de capa"),
          pairSecond.valueReads == 0 && pairSecond.cacheHits >= 2,
          QStringLiteral("%1 lecturas y %2 aciertos con dos capas")
            .arg(pairSecond.valueReads)
            .arg(pairSecond.cacheHits));
  }

  if (asJson)
  {
    QJsonObject root;
    root.insert(QStringLiteral("ok"), ok);
    root.insert(QStringLiteral("checks"), executed);
    root.insert(QStringLiteral("omitted"), omitted);
    root.insert(QStringLiteral("fields"), QJsonArray::fromStringList(fieldNames));
    writeOut(QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented)).trimmed());
  }

  return ok ? ExitOk : ExitRenderFailed;
}

/**
 * Comprueba que el mapa se redibuja al cambiar la simbologia o la visibilidad de
 * una capa (`--check-refresh`).
 *
 * Es una prueba de contrato, no de rendimiento: el lienzo guarda el ultimo cuadro
 * para reutilizarlo al desplazar el mapa, y una cache mal invalidada hacia que un
 * cambio de estilo o de visibilidad no se viera hasta mover la vista. Aqui se
 * reproduce exactamente esa secuencia y se compara pixel a pixel.
 */
int checkRefresh(const QStringList &layerPaths, const QSize &size, bool asJson)
{
  if (layerPaths.isEmpty())
  {
    writeErr(QStringLiteral("Se necesita una capa: minigis --check-refresh -l capa.shp"));
    return ExitUsage;
  }

  const QString path = layerPaths.first();
  if (!QFileInfo::exists(path))
  {
    writeErr(QStringLiteral("No existe el archivo: %1").arg(QDir::toNativeSeparators(path)));
    return ExitFileNotFound;
  }

  Error error;
  const std::shared_ptr<VectorLayer> layer = VectorLayer::open(path, &error);
  if (!layer)
  {
    writeErr(error.toText());
    return ExitOpenFailed;
  }

  attachGeometryStore(layer, 4326, true);

  MapCanvas canvas;
  canvas.setDestinationEpsg(4326);
  canvas.resize(size);
  canvas.addLayer(layer, true);

  bool ok = true;
  const auto check = [&ok](const QString &name, bool passed, const QString &detail) {
    writeOut(QStringLiteral("%1 %2%3")
               .arg(passed ? QStringLiteral("OK  ") : QStringLiteral("FALLO"))
               .arg(name, detail.isEmpty() ? QString() : QStringLiteral(" — ") + detail));
    if (!passed)
      ok = false;
  };

  // 1) Cuadro de referencia y comprobacion de que la cache se reutiliza cuando
  //    no ha cambiado nada (si no, la prueba de abajo no probaria nada).
  const QImage base = canvas.renderToImage(size, false);
  const qint64 basePainted = countPaintedPixels(base);
  const QImage repeated = canvas.renderToImage(size, false);
  check(QStringLiteral("cuadro estable con el mismo estado"), repeated == base,
        QStringLiteral("%1 pixeles pintados").arg(basePainted));

  if (basePainted == 0)
  {
    writeErr(QStringLiteral("La capa no pinta nada en la vista; la prueba no seria concluyente."));
    return ExitRenderFailed;
  }

  // 2) Cambio de simbologia (lo que hace el boton Aceptar del dialogo de estilo).
  Style style = layer->style();
  style.fillColor = QColor(230, 70, 40);
  style.strokeColor = QColor(110, 0, 0);
  style.fillEnabled = true;
  style.strokeWidth = 3.0;
  style.pointSize = 11.0;
  layer->setStyle(style);

  const QImage styled = canvas.renderToImage(size, false);
  check(QStringLiteral("la simbologia nueva se ve en el mapa"), styled != base,
        QStringLiteral("%1 pixeles pintados").arg(countPaintedPixels(styled)));

  // 3) Ocultar la capa (lo que hace el check del listado de capas).
  layer->setVisible(false);
  const QImage hidden = canvas.renderToImage(size, false);
  const qint64 hiddenPainted = countPaintedPixels(hidden);
  check(QStringLiteral("la capa oculta desaparece del mapa"), hiddenPainted == 0,
        QStringLiteral("%1 pixeles pintados").arg(hiddenPainted));

  // 4) Volver a mostrarla debe recuperar exactamente el cuadro anterior.
  layer->setVisible(true);
  const QImage shown = canvas.renderToImage(size, false);
  check(QStringLiteral("al volver a mostrarla se recupera el dibujo"), shown == styled, QString());

  // 5) Paneo: reutilizar el cuadro anterior (copiarlo y repintar solo la franja
  //    descubierta) debe dar EXACTAMENTE lo mismo que redibujar desde cero. Si la
  //    copia y la franja no encajan aparece una costura o queda una banda sin
  //    pintar: son los fallos que se ven al desplazar el mapa. Se prueban las
  //    cuatro direcciones y diagonales, con desplazamientos fraccionarios
  //    (ejercitan el ajuste a la rejilla de pixeles) y GRANDES (hacen evidente
  //    cualquier banda que se quede sin pintar).
  //
  //    Antes se acerca la vista: si el contenido no llega a los bordes del
  //    lienzo, una banda sin pintar en el borde no produce ninguna diferencia y la
  //    prueba no la veria. Ese fue el punto ciego que dejo pasar el fallo del
  //    rectangulo cubierto.
  {
    const Rectangle fullExtent = layer->extentInEpsg(4326);
    if (fullExtent.isValid())
    {
      const double halfWidth = fullExtent.width() * 0.25;
      const double halfHeight = fullExtent.height() * 0.25;
      canvas.setExtent(Rectangle(fullExtent.centerX() - halfWidth, fullExtent.centerY() - halfHeight,
                                 fullExtent.centerX() + halfWidth, fullExtent.centerY() + halfHeight)
                         .adjustedToAspect(double(size.width()) / double(size.height())));
    }
  }

  const double pans[][2] = {{3.7, 0.0},    {-3.7, 0.0},    {0.0, 3.7},    {0.0, -3.7},  {5.2, -4.3},
                            {0.4, 0.4},    {37.0, 0.0},    {-41.0, 12.0}, {0.0, 55.0},  {-17.0, -63.0},
                            {123.0, -29.0}, {-210.0, 97.0}};
  qint64 worstPanDifferences = 0;
  QString worstPanCase;

  for (const auto &pan : pans)
  {
    const double unitsPerPixel = canvas.mapUnitsPerPixel();
    const Rectangle extentBeforePan = canvas.extent();

    canvas.setExtent(Rectangle(extentBeforePan.xMin() + pan[0] * unitsPerPixel,
                               extentBeforePan.yMin() - pan[1] * unitsPerPixel,
                               extentBeforePan.xMax() + pan[0] * unitsPerPixel,
                               extentBeforePan.yMax() - pan[1] * unitsPerPixel));
    const QImage pannedWithReuse = canvas.renderToImage(size, false);

    // Volcado para diagnostico visual: permite comparar la parte copiada con la
    // franja repintada cuando la comprobacion falla.
    if (g_verbose)
    {
      pannedWithReuse.save(QStringLiteral("pan_reuse.png"));
      logVerbose(QStringLiteral("paneo (%1,%2): reutilizado en %3 ms")
                   .arg(pan[0]).arg(pan[1]).arg(canvas.lastReuseMilliseconds()));
    }

    canvas.refreshMap(); // descarta la cache: el mismo encuadre, pero dibujado entero
    const QImage pannedFullRender = canvas.renderToImage(size, false);
    if (g_verbose)
      pannedFullRender.save(QStringLiteral("pan_full.png"));

    const qint64 differences = countVisibleDifferences(pannedWithReuse, pannedFullRender, 8);

    if (differences > worstPanDifferences)
    {
      worstPanDifferences = differences;
      worstPanCase = QStringLiteral("(%1, %2) px").arg(pan[0]).arg(pan[1]);
    }
  }

  check(QStringLiteral("el paneo reutilizado coincide con el redibujado completo"), worstPanDifferences == 0,
        QStringLiteral("%1 pixeles distintos de %2 en el peor caso %3")
          .arg(worstPanDifferences)
          .arg(size.width() * size.height())
          .arg(worstPanCase.isEmpty() ? QStringLiteral("(ninguno)") : worstPanCase));

  // 6) Lo mismo en modo borrador, que es el que se ve MIENTRAS se arrastra: se
  //    dibuja a media resolucion (como hace paintEvent) y tiene su propia cache.
  const QSize draftSize(std::max(1, size.width() / 2), std::max(1, size.height() / 2));
  qint64 worstDraftDifferences = 0;
  QString draftDetail;

  // Antes de comparar, se comprueba que dibujar dos veces el MISMO estado (sin
  // cache de por medio) da exactamente el mismo resultado: si el propio dibujado
  // no fuese determinista a nivel de pixel, la comparacion de abajo no
  // significaria nada.
  {
    canvas.refreshMap();
    const QImage firstDraft = canvas.renderToImage(draftSize, true);
    canvas.refreshMap();
    const QImage secondDraft = canvas.renderToImage(draftSize, true);

    QString sameStateDetail;
    const qint64 sameStateDifferences = countVisibleDifferences(firstDraft, secondDraft, 8, &sameStateDetail);
    check(QStringLiteral("el mismo estado dibuja lo mismo en borrador"), sameStateDifferences == 0,
          QStringLiteral("%1 pixeles distintos %2").arg(sameStateDifferences).arg(sameStateDetail));
  }

  for (const auto &pan : pans)
  {
    const double draftUnitsPerPixel = canvas.mapUnitsPerPixel();
    const Rectangle extentBeforeDraft = canvas.extent();

    canvas.setExtent(Rectangle(extentBeforeDraft.xMin() + pan[0] * draftUnitsPerPixel,
                               extentBeforeDraft.yMin() - pan[1] * draftUnitsPerPixel,
                               extentBeforeDraft.xMax() + pan[0] * draftUnitsPerPixel,
                               extentBeforeDraft.yMax() - pan[1] * draftUnitsPerPixel));
    const QImage draftWithReuse = canvas.renderToImage(draftSize, true);

    canvas.refreshMap();
    const QImage draftFullRender = canvas.renderToImage(draftSize, true);

    QString firstDifference;
    const qint64 draftDifferences = countVisibleDifferences(draftWithReuse, draftFullRender, 8, &firstDifference);
    logVerbose(QStringLiteral("borrador paso (%1,%2): desplazamiento %3,%4 px de borrador -> %5 diferencias %6")
                 .arg(pan[0])
                 .arg(pan[1])
                 .arg(static_cast<double>(canvas.extent().xMin() - extentBeforeDraft.xMin()) * canvas.mapUnitsPerPixel() * 0.5, 0, 'f', 2)
                 .arg(static_cast<double>(canvas.extent().yMax() - extentBeforeDraft.yMax()) * canvas.mapUnitsPerPixel() * 0.5, 0, 'f', 2)
                 .arg(draftDifferences)
                 .arg(firstDifference));
    if (draftDifferences < 0)
    {
      worstDraftDifferences = -1;
      break;
    }

    if (draftDifferences > worstDraftDifferences)
    {
      worstDraftDifferences = draftDifferences;
      draftDetail = firstDifference;
    }
  }

  // Criterio del camino de borrador: se tolera una fraccion minima (0,1 % de los
  // pixeles) porque al dibujar una franja recortada Qt suaviza de forma algo
  // distinta los simbolos que caen sobre el borde del recorte (medido: 5 pixeles
  // de 60.000). Lo que NO se tolera es una costura: el fallo original desplazaba
  // todo el contenido copiado y producia miles de pixeles distintos (6 %).
  {
    const qint64 allowedDraftDifferences = static_cast<qint64>(draftSize.width()) * draftSize.height() / 1000;
    check(QStringLiteral("el paneo en borrador coincide con el redibujado (media resolucion)"),
          worstDraftDifferences >= 0 && worstDraftDifferences <= allowedDraftDifferences,
          QStringLiteral("%1 pixeles distintos de %2 (tolerancia %3) %4")
            .arg(worstDraftDifferences)
            .arg(draftSize.width() * draftSize.height())
            .arg(allowedDraftDifferences)
            .arg(draftDetail));
  }

  if (asJson)
  {
    QJsonObject root;
    root.insert(QStringLiteral("ok"), ok);
    root.insert(QStringLiteral("paintedBase"), static_cast<double>(basePainted));
    root.insert(QStringLiteral("paintedHidden"), static_cast<double>(hiddenPainted));
    root.insert(QStringLiteral("panDifferences"), static_cast<double>(worstPanDifferences));
    writeOut(QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented)).trimmed());
  }

  return ok ? ExitOk : ExitRenderFailed;
}

/**
 * Comprueba la grilla del lienzo (`--check-grid`).
 *
 * La grilla es una superposicion: no debe alterar la geometria cacheada, y sus
 * tres modos tienen que producir dibujos distintos. Las comprobaciones usan las
 * estadisticas de lineas y comparaciones de imagen, sin abrir ventana.
 */
int checkGrid(const QSize &size, bool asJson)
{
  if (size.isEmpty())
  {
    writeErr(QStringLiteral("Tamano no valido para --check-grid."));
    return ExitUsage;
  }

  MapCanvas canvas;
  canvas.resize(size);
  canvas.setDestinationEpsg(4326);
  // Sin capas no hay extension natural: se fija una para que el cuadro no salga
  // vacio antes de llegar a dibujar la grilla.
  canvas.setExtent(Rectangle(-1.0, -1.0, 1.0, 1.0));

  bool ok = true;
  const auto check = [&ok](const QString &name, bool passed, const QString &detail) {
    writeOut(QStringLiteral("%1 %2%3")
               .arg(passed ? QStringLiteral("OK  ") : QStringLiteral("FALLO"))
               .arg(name, detail.isEmpty() ? QString() : QStringLiteral(" — ") + detail));
    if (!passed)
      ok = false;
  };

  const QImage empty = canvas.renderToImage(size, false);

  GridStyle style;
  style.visible = true;
  style.mode = GridMode::Clean;
  style.spacingPixels = 64;
  style.subdivisions = 0;
  style.angleDegrees = 0.0;
  style.opacity = 100;
  style.color = QColor(0, 0, 0);

  canvas.setGridStyle(style);
  const QImage clean = canvas.renderToImage(size, false);
  const GridRenderer::FrameStats cleanStats = canvas.gridFrameStats();

  const int expectedMajorLines =
    (static_cast<int>(std::floor((size.width() / 2.0) / style.spacingPixels + 1e-9)) * 2 + 1)
    + (static_cast<int>(std::floor((size.height() / 2.0) / style.spacingPixels + 1e-9)) * 2 + 1);

  check(QStringLiteral("la grilla limpia dibuja las lineas esperadas"),
        cleanStats.majorLines == expectedMajorLines && cleanStats.minorLines == 0 && !cleanStats.skipped,
        QStringLiteral("%1 lineas (esperadas %2)").arg(cleanStats.majorLines).arg(expectedMajorLines));
  check(QStringLiteral("la grilla se ve sobre el fondo"), countVisibleDifferences(empty, clean, 0) > 0,
        QStringLiteral("%1 pixeles pintados").arg(countPaintedPixels(clean)));

  // La grilla se dibuja fuera de la cache: el cuadro de geometria se reutiliza y
  // la superposicion se regenera encima.
  const QImage repeated = canvas.renderToImage(size, false);
  check(QStringLiteral("la grilla no invalida el cuadro cacheado"),
        canvas.lastFrameReused() && repeated == clean, QString());

  style.angleDegrees = 30.0;
  canvas.setGridStyle(style);
  const QImage rotated = canvas.renderToImage(size, false);
  check(QStringLiteral("el angulo gira la grilla"), countVisibleDifferences(clean, rotated, 0) > 0,
        QStringLiteral("%1 pixeles distintos").arg(countVisibleDifferences(clean, rotated, 0)));

  style.angleDegrees = 0.0;
  style.subdivisions = 3;
  canvas.setGridStyle(style);
  const QImage subdivided = canvas.renderToImage(size, false);
  check(QStringLiteral("las subdivisiones anaden lineas"),
        canvas.gridFrameStats().minorLines > 0 && countVisibleDifferences(clean, subdivided, 0) > 0,
        QStringLiteral("%1 lineas intermedias").arg(canvas.gridFrameStats().minorLines));

  GridStyle saturate = style;
  saturate.mode = GridMode::Saturate;
  saturate.subdivisions = 0;
  canvas.setGridStyle(saturate);
  const QImage saturated = canvas.renderToImage(size, false);

  GridStyle fade = saturate;
  fade.mode = GridMode::Fade;
  canvas.setGridStyle(fade);
  const QImage faded = canvas.renderToImage(size, false);

  check(QStringLiteral("los tres modos se dibujan distinto"),
        countVisibleDifferences(clean, saturated, 0) > 0
          && countVisibleDifferences(clean, faded, 0) > 0
          && countVisibleDifferences(saturated, faded, 0) > 0,
        QStringLiteral("limpia/satura: %1, limpia/desvanece: %2")
          .arg(countVisibleDifferences(clean, saturated, 0))
          .arg(countVisibleDifferences(clean, faded, 0)));

  GridStyle colored = style;
  colored.subdivisions = 0;
  colored.color = QColor(220, 30, 30);
  canvas.setGridStyle(colored);
  const QImage red = canvas.renderToImage(size, false);
  check(QStringLiteral("el color de la grilla se aplica"), countVisibleDifferences(clean, red, 0) > 0,
        QStringLiteral("%1 pixeles distintos").arg(countVisibleDifferences(clean, red, 0)));

  GridStyle transparent;
  transparent.visible = true;
  transparent.spacingPixels = style.spacingPixels;
  transparent.subdivisions = 0;
  transparent.opacity = 0;
  canvas.setGridStyle(transparent);
  const QImage hidden = canvas.renderToImage(size, false);
  check(QStringLiteral("la opacidad cero apaga la grilla"),
        countVisibleDifferences(empty, hidden, 0) == 0 && canvas.gridFrameStats().majorLines == 0,
        QStringLiteral("%1 pixeles distintos del fondo").arg(countVisibleDifferences(empty, hidden, 0)));

  GridStyle tooFine = style;
  tooFine.spacingPixels = 2;
  canvas.setGridStyle(tooFine);
  const QImage fine = canvas.renderToImage(size, false);
  check(QStringLiteral("un espaciado minimo no bloquea el dibujo"),
        canvas.gridFrameStats().skipped && canvas.gridFrameStats().majorLines == 0
          && countVisibleDifferences(empty, fine, 0) == 0,
        QString());

  if (asJson)
  {
    QJsonObject root;
    root.insert(QStringLiteral("ok"), ok);
    root.insert(QStringLiteral("majorLines"), cleanStats.majorLines);
    root.insert(QStringLiteral("minorLines"), cleanStats.minorLines);
    root.insert(QStringLiteral("expectedMajorLines"), expectedMajorLines);
    root.insert(QStringLiteral("paintedPixels"), static_cast<double>(countPaintedPixels(clean)));
    writeOut(QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented)).trimmed());
  }

  return ok ? ExitOk : ExitRenderFailed;
}

/**
 * Comprueba que un archivo con varias capas vectoriales (un GeoPackage) se abre
 * entero y que el panel lo presenta agrupado (`--check-layers`).
 *
 * Es la prueba de contrato del fallo original: al abrir un GeoPackage solo se
 * cargaba la primera capa, de modo que ni el mapa ni el panel mostraban el resto
 * del archivo. Se comprueba contra `VectorLayer::layerNames()`, que es la
 * enumeracion que hace GDAL, y no contra una lista escrita a mano.
 */
int checkLayers(const QStringList &layerPaths, bool asJson)
{
  if (layerPaths.isEmpty())
  {
    writeErr(QStringLiteral("Se necesita un archivo: minigis --check-layers -l capa.gpkg"));
    return ExitUsage;
  }

  bool ok = true;
  const auto check = [&ok](const QString &name, bool passed, const QString &detail) {
    writeOut(QStringLiteral("%1 %2%3")
               .arg(passed ? QStringLiteral("OK  ") : QStringLiteral("FALLO"))
               .arg(name, detail.isEmpty() ? QString() : QStringLiteral(" — ") + detail));
    if (!passed)
      ok = false;
  };

  /** Un archivo de entrada y las capas que GDAL dice que contiene. */
  struct ExpectedFile
  {
    QString container;
    QStringList layers;
  };
  QVector<ExpectedFile> expected;

  int vectorLayers = 0;
  int expectedGroups = 0;
  for (const QString &path : layerPaths)
  {
    if (!QFileInfo::exists(path))
    {
      writeErr(QStringLiteral("No existe el archivo: %1").arg(QDir::toNativeSeparators(path)));
      return ExitFileNotFound;
    }

    Error error;
    const QStringList names = VectorLayer::layerNames(path, &error);
    if (names.isEmpty())
    {
      // Un raster no aporta capas vectoriales: no es el objeto de esta prueba.
      logVerbose(QStringLiteral("%1 no es vectorial; se omite").arg(QDir::toNativeSeparators(path)));
      continue;
    }

    ExpectedFile file;
    file.container = QFileInfo(path).fileName();
    file.layers = names;
    expected.push_back(file);

    vectorLayers += names.size();
    if (names.size() > 1)
      ++expectedGroups;
  }

  if (expected.isEmpty())
  {
    writeErr(QStringLiteral("Ninguno de los archivos indicados contiene capas vectoriales."));
    return ExitOpenFailed;
  }

  // Se carga a traves de la ventana real (con su cargador en segundo plano): asi
  // la comprobacion cubre el mismo camino que usa el usuario.
  MainWindow window(nullptr, false);
  window.loadPaths(layerPaths);
  if (!window.waitForLoading(300000))
  {
    writeErr(QStringLiteral("La carga de capas no termino a tiempo."));
    return ExitOpenFailed;
  }

  const int loadedLayers = static_cast<int>(window.canvas()->layers().size());
  check(QStringLiteral("se cargan todas las capas del archivo"), loadedLayers == vectorLayers,
        QStringLiteral("%1 cargadas, %2 en los archivos").arg(loadedLayers).arg(vectorLayers));

  // Coherencia de SRC: si el archivo declara SRC en alguna capa, ninguna otra capa
  // del mismo archivo puede quedarse sin el. Un GeoPackage puede dejar capas con
  // srs_id 99999 ("Undefined SRS"); sin heredar el SRC no se reproyectan y sus
  // coordenadas caen fuera de la vista.
  {
    QStringList sourcesWithSrs;
    for (const std::shared_ptr<VectorLayer> &layer : window.canvas()->layers())
    {
      if (layer->spatialRef() && !sourcesWithSrs.contains(layer->sourcePath()))
        sourcesWithSrs << layer->sourcePath();
    }

    QStringList withoutSrs;
    int assumedSrs = 0;
    for (const std::shared_ptr<VectorLayer> &layer : window.canvas()->layers())
    {
      if (layer->hasAssumedSrs())
        ++assumedSrs;
      else if (!layer->spatialRef() && sourcesWithSrs.contains(layer->sourcePath()))
        withoutSrs << layer->name();
    }

    check(QStringLiteral("cada capa usa el SRC del archivo (declarado o asumido)"),
          withoutSrs.isEmpty(),
          withoutSrs.isEmpty()
            ? QStringLiteral("%1 capa(s) heredan el SRC de otra capa del archivo").arg(assumedSrs)
            : QStringLiteral("sin SRC: %1").arg(withoutSrs.join(QStringLiteral(", "))));
  }

  // Estructura del panel: un item de grupo con las capas como subitems.
  const std::vector<LayerPanel::TreeRow> rows = window.layerTreeRows();

  struct ShownGroup
  {
    QString name;
    QStringList children;
  };
  QVector<ShownGroup> groups;

  for (size_t index = 0; index < rows.size();)
  {
    if (!rows[index].isGroup)
    {
      ++index;
      continue;
    }

    ShownGroup group;
    group.name = rows[index].name;
    ++index;
    while (index < rows.size() && rows[index].depth > 0)
    {
      group.children << rows[index].name;
      ++index;
    }
    groups.push_back(group);
  }

  check(QStringLiteral("el panel agrupa las capas bajo el nombre del archivo"),
        groups.size() == expectedGroups,
        QStringLiteral("%1 grupo(s) para %2 archivo(s) con varias capas")
          .arg(groups.size())
          .arg(expectedGroups));

  for (const ExpectedFile &file : expected)
  {
    if (file.layers.size() < 2)
    {
      // Un archivo de una sola capa se muestra como una fila suelta: agruparlo
      // anadiria una carpeta sin nada que separar.
      bool found = false;
      for (const LayerPanel::TreeRow &row : rows)
      {
        if (!row.isGroup && file.layers.contains(row.name))
          found = true;
      }
      check(QStringLiteral("«%1» se muestra como una fila suelta").arg(file.container), found,
            file.layers.join(QStringLiteral(", ")));
      continue;
    }

    QStringList shown;
    for (const ShownGroup &group : groups)
    {
      if (group.name == file.container)
      {
        shown = group.children;
        break;
      }
    }

    check(QStringLiteral("«%1» aparece como un item con %2 capas")
            .arg(file.container)
            .arg(file.layers.size()),
          shown == file.layers,
          shown.isEmpty() ? QStringLiteral("no se encontro el grupo")
                          : QStringLiteral("%1 subitem(s): %2")
                              .arg(shown.size())
                              .arg(shown.join(QStringLiteral(", "))));
  }

  // Encuadre inicial: el mapa debe mostrar TODO lo que se acaba de abrir. Si solo
  // se encuadra la primera capa, las demas quedan fuera de la vista y el archivo
  // se ve "a medias", aunque el panel las liste todas.
  {
    const Rectangle view = window.canvas()->extent();
    QStringList outsideView;

    for (const std::shared_ptr<VectorLayer> &layer : window.canvas()->layers())
    {
      const Rectangle layerExtent = layer->extentInEpsg(window.canvas()->destinationEpsg());
      if (!layerExtent.isValid() || !view.isValid())
        continue;

      const double toleranceX = view.width() * 0.02;
      const double toleranceY = view.height() * 0.02;
      const bool covered = layerExtent.xMin() >= view.xMin() - toleranceX
                           && layerExtent.xMax() <= view.xMax() + toleranceX
                           && layerExtent.yMin() >= view.yMin() - toleranceY
                           && layerExtent.yMax() <= view.yMax() + toleranceY;
      if (!covered)
        outsideView << layer->name();
    }

    check(QStringLiteral("el encuadre inicial incluye todas las capas del archivo"),
          outsideView.isEmpty(),
          outsideView.isEmpty()
            ? QStringLiteral("vista %1 (%2)").arg(view.toString(), crsLabel(window.canvas()->destinationEpsg()))
            : QStringLiteral("fuera de la vista: %1 (vista %2)").arg(outsideView.join(QStringLiteral(", ")),
                                                                     view.toString()));
  }

  // Cada capa debe aportar pixeles propios al mapa: una capa cargada que no se
  // dibuja es justo el fallo que se comprueba. Se aisla cada capa (ocultando las
  // demas y los raster) y se encuadra SU extension, de modo que el resultado no
  // dependa de que sus elementos caigan en menos de un pixel en la vista general
  // (el encuadre general se comprueba aparte, mas arriba).
  {
    const QSize mapSize(800, 600);
    const Rectangle initialView = window.canvas()->extent();
    const size_t layerCount = window.canvas()->layers().size();

    std::vector<bool> layerVisibility;
    layerVisibility.reserve(layerCount);
    for (const std::shared_ptr<VectorLayer> &layer : window.canvas()->layers())
      layerVisibility.push_back(layer->isVisible());

    std::vector<bool> rasterVisibility;
    rasterVisibility.reserve(window.canvas()->rasterLayers().size());
    for (const std::shared_ptr<RasterLayer> &raster : window.canvas()->rasterLayers())
      rasterVisibility.push_back(raster->isVisible());

    QStringList notDrawn;
    for (size_t index = 0; index < layerCount; ++index)
    {
      for (size_t other = 0; other < layerCount; ++other)
        window.canvas()->layers()[other]->setVisible(other == index);
      for (const std::shared_ptr<RasterLayer> &raster : window.canvas()->rasterLayers())
        raster->setVisible(false);

      window.canvas()->zoomToExtent(
        window.canvas()->layers()[index]->extentInEpsg(window.canvas()->destinationEpsg()));
      window.canvas()->refreshMap();
      if (countPaintedPixels(window.canvas()->renderToImage(mapSize)) == 0)
        notDrawn << window.canvas()->layers()[index]->name();
    }

    for (size_t index = 0; index < layerCount; ++index)
      window.canvas()->layers()[index]->setVisible(layerVisibility[index]);
    for (size_t index = 0; index < window.canvas()->rasterLayers().size(); ++index)
      window.canvas()->rasterLayers()[index]->setVisible(rasterVisibility[index]);
    if (initialView.isValid())
      window.canvas()->setExtent(initialView);
    window.canvas()->refreshMap();

    check(QStringLiteral("cada capa del archivo se dibuja en el mapa"), notDrawn.isEmpty(),
          notDrawn.isEmpty() ? QStringLiteral("%1 capa(s) con pixeles propios").arg(layerCount)
                             : QStringLiteral("sin dibujar: %1").arg(notDrawn.join(QStringLiteral(", "))));
  }

  if (asJson)
  {
    QJsonObject root;
    root.insert(QStringLiteral("ok"), ok);
    root.insert(QStringLiteral("layers"), loadedLayers);
    root.insert(QStringLiteral("groups"), groups.size());
    writeOut(QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented)).trimmed());
  }

  return ok ? ExitOk : ExitRenderFailed;
}

/**
 * Transforma un punto del SRC nativo de la capa a EPSG:4326 con GDAL.
 * Es el oraculo independiente que usa --check-raster para comprobar el encuadre.
 */
bool transformRasterPointTo4326(const RasterLayer &layer, double x, double y, double *longitude, double *latitude)
{
  const OGRSpatialReference *source = layer.spatialRef();
  if (!source)
    return false;

  OGRSpatialReference destination;
  if (destination.importFromEPSG(4326) != OGRERR_NONE)
    return false;
  destination.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);

  std::unique_ptr<OGRSpatialReference> sourceClone(source->Clone());
  if (!sourceClone)
    return false;
  sourceClone->SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);

  std::unique_ptr<OGRCoordinateTransformation> transformation(
    OGRCreateCoordinateTransformation(sourceClone.get(), &destination));
  if (!transformation)
    return false;

  double px = x;
  double py = y;
  if (!transformation->Transform(1, &px, &py))
    return false;

  *longitude = px;
  *latitude = py;
  return true;
}

/**
 * Diagnostico del dibujado raster (sin ventana).
 *
 * Comprueba pixel a pixel lo que una prueba de rendimiento no ve: cuadrantes en
 * su sitio, extension, reproyeccion, NoData, estiramiento, paleta, redibujado
 * al cambiar el estilo, invariante del paneo reutilizado y lectura acotada.
 */
int checkRaster(const QStringList &layerPaths, const QSize &size, bool asJson)
{
  if (layerPaths.isEmpty())
  {
    writeErr(QStringLiteral("Se necesita al menos un raster, por ejemplo:"));
    writeErr(QStringLiteral("  minigis --check-raster -l data/sample/rasters/ortho_rgb.tif"));
    return ExitUsage;
  }

  std::shared_ptr<RasterLayer> rgbLayer;
  std::shared_ptr<RasterLayer> demLayer;
  std::shared_ptr<RasterLayer> paletteLayer;

  for (const QString &path : layerPaths)
  {
    if (!QFileInfo::exists(path))
    {
      writeErr(QStringLiteral("No existe el archivo: %1").arg(QDir::toNativeSeparators(path)));
      return ExitFileNotFound;
    }

    Error error;
    const std::shared_ptr<RasterLayer> layer = RasterLayer::open(path, &error);
    if (!layer)
    {
      writeErr(error.toText());
      return ExitOpenFailed;
    }

    const QString name = layer->name().toLower();
    if (name.contains(QStringLiteral("ortho")))
      rgbLayer = layer;
    else if (name.contains(QStringLiteral("dem")))
      demLayer = layer;
    else if (name.contains(QStringLiteral("landcover")) || name.contains(QStringLiteral("palette")))
      paletteLayer = layer;
    else if (!rgbLayer)
      rgbLayer = layer;
  }

  if (!rgbLayer && !demLayer && !paletteLayer)
  {
    writeErr(QStringLiteral("No hay capas raster que comprobar."));
    return ExitNoLayers;
  }

  bool ok = true;
  qint64 quadrantMatches = -1;
  double extentError = -1.0;
  double warpError = -1.0;
  qint64 transparentPixels = -1;
  qint64 percentClipRange = -1;
  qint64 percentileDifferences = -1;
  qint64 minMaxRange = -1;
  qint64 paletteMatches = -1;
  qint64 restyledPixels = -1;
  qint64 reuseDifferences = -1;
  qint64 bytesRead = -1;
  qint64 bytesLimit = -1;
  qint64 marginPixels = -1;
  bool defaultStretchNone = false;

  const auto check = [&ok](const QString &name, bool passed, const QString &detail) {
    writeOut(QStringLiteral("%1 %2%3")
               .arg(passed ? QStringLiteral("OK  ") : QStringLiteral("FALLO"))
               .arg(name, detail.isEmpty() ? QString() : QStringLiteral(" — ") + detail));
    if (!passed)
      ok = false;
  };

  const QColor background(248, 248, 244);

  // Misma transformacion que MapToPixel, para calcular donde debe caer cada cosa.
  const auto mapToPixel = [](const Rectangle &extent, const QSize &imageSize, double x, double y) {
    const double scale = std::min(static_cast<double>(imageSize.width()) / extent.width(),
                                  static_cast<double>(imageSize.height()) / extent.height());
    const double offsetX = (imageSize.width() - extent.width() * scale) / 2.0;
    const double offsetY = (imageSize.height() - extent.height() * scale) / 2.0;
    return QPointF(offsetX + (x - extent.xMin()) * scale, offsetY + (extent.yMax() - y) * scale);
  };

  const auto pixelAt = [](const QImage &image, const QPointF &point) {
    const int x = std::clamp(static_cast<int>(std::lround(point.x())), 0, image.width() - 1);
    const int y = std::clamp(static_cast<int>(std::lround(point.y())), 0, image.height() - 1);
    return image.pixelColor(x, y);
  };

  const auto sameColor = [](const QColor &left, const QColor &right, int tolerance) {
    return std::abs(left.red() - right.red()) <= tolerance
           && std::abs(left.green() - right.green()) <= tolerance
           && std::abs(left.blue() - right.blue()) <= tolerance;
  };

  const auto isBackground = [&background](const QColor &color) {
    return (color.rgb() & 0x00FFFFFF) == (background.rgb() & 0x00FFFFFF);
  };

  const auto contentBounds = [&isBackground](const QImage &image, QRect *rect) {
    int minX = std::numeric_limits<int>::max();
    int minY = std::numeric_limits<int>::max();
    int maxX = -1;
    int maxY = -1;
    for (int y = 0; y < image.height(); ++y)
    {
      for (int x = 0; x < image.width(); ++x)
      {
        if (isBackground(image.pixelColor(x, y)))
          continue;
        minX = std::min(minX, x);
        minY = std::min(minY, y);
        maxX = std::max(maxX, x);
        maxY = std::max(maxY, y);
      }
    }
    if (maxX < 0)
      return false;
    *rect = QRect(QPoint(minX, minY), QPoint(maxX, maxY));
    return true;
  };

  // Rango de gris p2..p98 de lo dibujado (ignora el fondo), que es lo que el ojo
  // percibe como contraste: un unico pixel atipico no debe dominar la medida.
  const auto grayPercentileRange = [&isBackground](const QImage &image) {
    std::vector<int> values;
    values.reserve(static_cast<size_t>(image.width()) * image.height());
    for (int y = 0; y < image.height(); ++y)
    {
      for (int x = 0; x < image.width(); ++x)
      {
        const QColor color = image.pixelColor(x, y);
        if (!isBackground(color))
          values.push_back(color.red());
      }
    }
    if (values.empty())
      return qint64(0);
    std::sort(values.begin(), values.end());
    const auto percentile = [&values](double fraction) {
      const size_t last = values.size() - 1;
      return values[static_cast<size_t>(std::lround(fraction * last))];
    };
    return qint64(percentile(0.98) - percentile(0.02));
  };

  // --- 1) Ortofoto: cuadrantes, extension, redibujado, paneo y lectura ------
  if (rgbLayer)
  {
    const RasterStyle savedStyle = rgbLayer->style();
    const bool savedVisible = rgbLayer->isVisible();

    // Al abrir una imagen no se estira el contraste: los valores Byte se pintan
    // tal cual y el estiramiento es una eleccion del usuario en el dialogo.
    defaultStretchNone = savedStyle.stretch == RasterStyle::Stretch::None;
    check(QStringLiteral("estiramiento por defecto: ninguno"), defaultStretchNone,
          QStringLiteral("modo %1").arg(static_cast<int>(savedStyle.stretch)));

    RasterStyle style = savedStyle;
    style.stretch = RasterStyle::Stretch::None;
    style.opacity = 100;
    style.useNodata = true;
    if (rgbLayer->bandCount() >= 3)
    {
      style.bandMode = RasterStyle::BandMode::Rgb;
      style.redBand = 1;
      style.greenBand = 2;
      style.blueBand = 3;
      style.alphaBand = rgbLayer->bandCount() >= 4 ? 4 : 0;
    }
    rgbLayer->setStyle(style);

    const Rectangle extent(-4.85, 39.8, -2.75, 41.2);

    MapCanvas canvas;
    canvas.setDestinationEpsg(4326);
    canvas.resize(size);
    canvas.addRasterLayer(rgbLayer, false);
    canvas.setExtent(extent);
    const QImage image = canvas.renderToImage(size, false);

    struct QuadrantSample
    {
      const char *name;
      double longitude;
      double latitude;
      QColor color;
    };
    const QuadrantSample quadrants[4] = {
      {"NO", -4.2, 40.85, QColor(220, 50, 50)},
      {"NE", -3.4, 40.85, QColor(50, 180, 70)},
      {"SO", -4.2, 40.15, QColor(40, 80, 200)},
      {"SE", -3.4, 40.15, QColor(245, 245, 245)}};

    quadrantMatches = 0;
    for (const QuadrantSample &sample : quadrants)
    {
      const QColor color = pixelAt(image, mapToPixel(extent, size, sample.longitude, sample.latitude));
      if (sameColor(color, sample.color, 2))
        ++quadrantMatches;
    }
    check(QStringLiteral("cuadrantes en su posicion"), quadrantMatches == 4,
          QStringLiteral("%1/4 colores esperados").arg(quadrantMatches));

    QRect bounds;
    if (contentBounds(image, &bounds))
    {
      const QPointF topLeft = mapToPixel(extent, size, -4.6, 41.2);
      const QPointF bottomRight = mapToPixel(extent, size, -3.0, 39.8);
      extentError = std::max({std::fabs(bounds.left() - topLeft.x()), std::fabs(bounds.right() - bottomRight.x()),
                              std::fabs(bounds.top() - topLeft.y()),
                              std::fabs(bounds.bottom() - bottomRight.y())});
    }
    check(QStringLiteral("extension del raster"), extentError >= 0.0 && extentError <= 1.5,
          QStringLiteral("error maximo %1 px").arg(QString::number(extentError, 'f', 1)));

    // Redibujado: cambiar el estilo debe verse sin mover la vista (revision).
    const QImage base = canvas.renderToImage(size, false);
    RasterStyle restyle = style;
    restyle.opacity = 40;
    rgbLayer->setStyle(restyle);
    const QImage restyled = canvas.renderToImage(size, false);
    restyledPixels = countVisibleDifferences(base, restyled, 0, nullptr);
    check(QStringLiteral("el cambio de estilo se ve en el mapa"), restyledPixels > 0,
          QStringLiteral("%1 pixeles distintos").arg(restyledPixels));

    rgbLayer->setVisible(false);
    const QImage hidden = canvas.renderToImage(size, false);
    const qint64 hiddenPainted = countPaintedPixels(hidden);
    check(QStringLiteral("la capa oculta desaparece del mapa"), hiddenPainted == 0,
          QStringLiteral("%1 pixeles pintados").arg(hiddenPainted));

    rgbLayer->setVisible(true);
    const QImage shown = canvas.renderToImage(size, false);
    check(QStringLiteral("al volver a mostrarla se recupera el dibujo"), shown == restyled, QString());

    // Paneo reutilizado == redibujado completo (0 pixeles en calidad).
    canvas.setExtent(extent);
    canvas.refreshMap();
    const QImage beforePan = canvas.renderToImage(size, false);
    const double shift = 37.0 * canvas.mapUnitsPerPixel();
    canvas.setExtent(Rectangle(extent.xMin() + shift, extent.yMin(), extent.xMax() + shift, extent.yMax()));
    const QImage reused = canvas.renderToImage(size, false);
    canvas.refreshMap();
    const QImage full = canvas.renderToImage(size, false);
    reuseDifferences = countVisibleDifferences(reused, full, 0, nullptr);
    check(QStringLiteral("el paneo reutilizado coincide con el redibujado"), reuseDifferences == 0,
          QStringLiteral("%1 pixeles distintos de %2")
            .arg(reuseDifferences)
            .arg(static_cast<qint64>(size.width()) * size.height()));

    bytesRead = canvas.rasterFrameStats().bytesRead;
    bytesLimit = static_cast<qint64>(size.width()) * size.height() * rgbLayer->bandCount() * 4;
    check(QStringLiteral("lectura acotada al lienzo"), bytesRead >= 0 && bytesRead <= bytesLimit,
          QStringLiteral("%1 MB por cuadro (limite %2 MB)")
            .arg(QString::number(static_cast<double>(bytesRead) / (1024.0 * 1024.0), 'f', 1))
            .arg(QString::number(static_cast<double>(bytesLimit) / (1024.0 * 1024.0), 'f', 1)));

    Q_UNUSED(beforePan);

    // 8) Margenes del warp. Al reproyectar, la huella del raster (girada) se
    //    mete en un rectangulo alineado a los ejes y las esquinas que sobran se
    //    rellenan de negro. Al cargar un mosaico por hojas, esos margenes
    //    opacos tapaban la hoja vecina y dejaban una cuna negra en cada union:
    //    el "desfase" que se ve entre imagenes contiguas. La ortofoto no tiene
    //    NoData ni ningun pixel negro propio, asi que cualquier negro delata un
    //    margen del warp que se esta dibujando.
    {
      MapCanvas projected;
      projected.setDestinationEpsg(25830);
      projected.resize(size);
      projected.addRasterLayer(rgbLayer, true);
      const QImage projectedImage = projected.renderToImage(size, false);

      marginPixels = 0;
      for (int y = 0; y < projectedImage.height(); ++y)
      {
        for (int x = 0; x < projectedImage.width(); ++x)
        {
          if (projectedImage.pixelColor(x, y) == QColor(0, 0, 0))
            ++marginPixels;
        }
      }

      check(QStringLiteral("sin margenes negros al reproyectar"), marginPixels == 0,
            QStringLiteral("%1 pixeles negros en %2x%3").arg(marginPixels).arg(size.width()).arg(size.height()));
    }

    rgbLayer->setStyle(savedStyle);
    rgbLayer->setVisible(savedVisible);
  }

  // --- 2) DEM: reproyeccion, NoData y estiramiento --------------------------
  if (demLayer)
  {
    const RasterStyle savedStyle = demLayer->style();

    RasterStyle style = savedStyle;
    style.stretch = RasterStyle::Stretch::PercentClip;
    style.useNodata = true;
    demLayer->setStyle(style);

    const Rectangle extent(-3.83078, 40.37419, -3.80678, 40.39019);

    MapCanvas canvas;
    canvas.setDestinationEpsg(4326);
    canvas.resize(size);
    canvas.addRasterLayer(demLayer, false);
    canvas.setExtent(extent);

    const QImage percentImage = canvas.renderToImage(size, false);

    const double *geoTransform = demLayer->geoTransform();
    double longitude = 0.0;
    double latitude = 0.0;
    const bool transformed =
      transformRasterPointTo4326(*demLayer, geoTransform[0] + demLayer->width() * geoTransform[1],
                                 geoTransform[3] + demLayer->height() * geoTransform[5], &longitude, &latitude);

    warpError = -1.0;
    if (transformed)
    {
      // Se recorre la diagonal desde fuera hacia dentro: la distancia al primer
      // pixel pintado es el error de colocacion de esa esquina.
      const QPointF corner = mapToPixel(extent, size, longitude, latitude);
      for (double distance = 6.0; distance >= -6.0; distance -= 0.5)
      {
        const QPointF sample = corner + QPointF(distance * 0.70710678, distance * 0.70710678);
        if (!isBackground(pixelAt(percentImage, sample)))
        {
          warpError = std::fabs(distance);
          break;
        }
      }
    }
    check(QStringLiteral("reproyeccion UTM->4326"), warpError >= 0.0 && warpError <= 1.5,
          QStringLiteral("error %1 px").arg(QString::number(warpError, 'f', 1)));

    // NoData: un bloque de 5x5 alrededor del pixel (2,2) del archivo debe ser fondo.
    transparentPixels = -1;
    double noDataLongitude = 0.0;
    double noDataLatitude = 0.0;
    if (transformRasterPointTo4326(*demLayer, geoTransform[0] + 2.5 * geoTransform[1],
                                   geoTransform[3] + 2.5 * geoTransform[5], &noDataLongitude, &noDataLatitude))
    {
      const QPointF center = mapToPixel(extent, size, noDataLongitude, noDataLatitude);
      transparentPixels = 0;
      for (int dy = -2; dy <= 2; ++dy)
      {
        for (int dx = -2; dx <= 2; ++dx)
        {
          if (isBackground(pixelAt(percentImage, center + QPointF(dx, dy))))
            ++transparentPixels;
        }
      }
    }
    check(QStringLiteral("NoData transparente"), transparentPixels == 25,
          QStringLiteral("%1 de 25 pixeles de fondo").arg(transparentPixels));

    percentClipRange = grayPercentileRange(percentImage);

    RasterStyle minMaxStyle = style;
    minMaxStyle.stretch = RasterStyle::Stretch::MinMax;
    demLayer->setStyle(minMaxStyle);
    const QImage minMaxImage = canvas.renderToImage(size, false);
    minMaxRange = grayPercentileRange(minMaxImage);

    check(QStringLiteral("estiramiento por percentiles"), percentClipRange >= 200 && minMaxRange <= 10,
          QStringLiteral("rango %1 (min-max: %2)").arg(percentClipRange).arg(minMaxRange));

    // El recorte de percentiles del estilo se aplica de verdad: con 40/60 el
    // dibujo no puede salir igual que con 2/98. Antes se ignoraba y salia igual.
    RasterStyle narrowStyle = style;
    narrowStyle.percentLow = 40.0;
    narrowStyle.percentHigh = 60.0;
    demLayer->setStyle(narrowStyle);
    const QImage narrowImage = canvas.renderToImage(size, false);
    percentileDifferences = countVisibleDifferences(narrowImage, percentImage, 0);
    check(QStringLiteral("el recorte de percentiles del estilo se aplica"), percentileDifferences > 100,
          QStringLiteral("%1 pixeles distintos entre 40-60 y 2-98").arg(percentileDifferences));

    demLayer->setStyle(savedStyle);
  }

  // --- 3) Paleta -----------------------------------------------------------
  if (paletteLayer)
  {
    const Rectangle extent(-4.85, 39.8, -2.75, 41.2);

    MapCanvas canvas;
    canvas.setDestinationEpsg(4326);
    canvas.resize(size);
    canvas.addRasterLayer(paletteLayer, false);
    canvas.setExtent(extent);
    const QImage image = canvas.renderToImage(size, false);

    struct PaletteSample
    {
      const char *name;
      int column;
      QColor color;
    };
    const PaletteSample samples[3] = {
      {"bosque", 10, QColor(70, 140, 70)},
      {"cultivo", 64, QColor(200, 180, 90)},
      {"agua", 120, QColor(70, 110, 180)}};

    paletteMatches = 0;
    for (const PaletteSample &sample : samples)
    {
      const double longitude = -4.6 + (sample.column + 0.5) / 128.0 * 1.6;
      const QColor color = pixelAt(image, mapToPixel(extent, size, longitude, 40.5));
      if (sameColor(color, sample.color, 0))
        ++paletteMatches;
    }
    check(QStringLiteral("paleta del archivo"), paletteMatches == 3,
          QStringLiteral("%1/3 clases con su color").arg(paletteMatches));

    // El indice 0 (NoData) no debe pintarse de negro.
    qint64 blackPixels = 0;
    for (int y = 0; y < image.height(); ++y)
    {
      for (int x = 0; x < image.width(); ++x)
      {
        const QColor color = image.pixelColor(x, y);
        if (color.red() == 0 && color.green() == 0 && color.blue() == 0)
          ++blackPixels;
      }
    }
    check(QStringLiteral("el NoData de la paleta no se pinta"), blackPixels == 0,
          QStringLiteral("%1 pixeles negros").arg(blackPixels));
  }

  // --- 6) Destino con SRC propio (WKT sin codigo EPSG) --------------------
  // El lienzo puede dibujarse en un SRC que no es EPSG (un proyecto con WKT
  // propio). Aqui se comprueba que el raster se reproyecta a el, en lugar de
  // quedarse sin dibujar o pintarse en sus coordenadas de origen.
  if (demLayer)
  {
    const QString mercator = QStringLiteral(
      "PROJCS[\"WGS_84_Pseudo-Mercator\",GEOGCS[\"GCS_WGS_1984\",DATUM[\"D_WGS_1984\","
      "SPHEROID[\"WGS_1984\",6378137.0,298.257223563]],PRIMEM[\"Greenwich\",0.0],"
      "UNIT[\"Degree\",0.0174532925199433]],PROJECTION[\"Mercator_Auxiliary_Sphere\"],"
      "PARAMETER[\"False_Easting\",0.0],PARAMETER[\"False_Northing\",0.0],"
      "PARAMETER[\"Central_Meridian\",0.0],PARAMETER[\"Standard_Parallel_1\",0.0],"
      "PARAMETER[\"Auxiliary_Sphere_Type\",0.0],UNIT[\"Meter\",1.0]]");
    const int customEpsg = registerCustomCrs(mercator);
    MapCanvas custom;
    custom.setDestinationEpsg(customEpsg);
    custom.resize(size);
    custom.addRasterLayer(demLayer, false);
    custom.setExtent(demLayer->extentInEpsg(customEpsg)
                       .adjustedToAspect(double(size.width()) / double(size.height())));
    const QImage customImage = custom.renderToImage(size, false);
    const qint64 customPainted = countPaintedPixels(customImage);
    check(QStringLiteral("un SRC de destino propio reproyecta el raster"), customPainted > 1000,
          QStringLiteral("%1 pixeles pintados en %2").arg(customPainted).arg(crsLabel(customEpsg)));
  }

  // --- 7) Precision del dialogo de estilo --------------------------------
  // Los controles muestran menos decimales que los que puede tener un proyecto.
  // Aceptar el dialogo sin tocar un campo no debe reescribirlo redondeado.
  if (demLayer)
  {
    RasterStyle precise = demLayer->style();
    precise.stretch = RasterStyle::Stretch::PercentClip;
    precise.percentLow = 12.345678901234;
    precise.percentHigh = 88.765432109876;
    precise.useCustomRange = true;
    precise.minValue = 0.1234567890123;
    precise.maxValue = 321.987654321;

    RasterStyleDialog dialog(demLayer->name(), demLayer->bandLabels(), precise, nullptr);
    const RasterStyle accepted = dialog.style();
    const bool preserved = accepted.percentLow == precise.percentLow
                           && accepted.percentHigh == precise.percentHigh
                           && accepted.minValue == precise.minValue
                           && accepted.maxValue == precise.maxValue;
    check(QStringLiteral("el dialogo no redondea los valores que no se tocan"), preserved,
          QStringLiteral("percentiles %1-%2, rango %3-%4")
            .arg(accepted.percentLow, 0, 'g', 15)
            .arg(accepted.percentHigh, 0, 'g', 15)
            .arg(accepted.minValue, 0, 'g', 15)
            .arg(accepted.maxValue, 0, 'g', 15));
  }

  if (asJson)
  {
    QJsonObject root;
    root.insert(QStringLiteral("ok"), ok);
    root.insert(QStringLiteral("quadrants"), static_cast<double>(quadrantMatches));
    root.insert(QStringLiteral("extent_error_px"), extentError);
    root.insert(QStringLiteral("warp_error_px"), warpError);
    root.insert(QStringLiteral("nodata_pixels"), static_cast<double>(transparentPixels));
    root.insert(QStringLiteral("percentclip_range"), static_cast<double>(percentClipRange));
    root.insert(QStringLiteral("percentclip_differences"), static_cast<double>(percentileDifferences));
    root.insert(QStringLiteral("minmax_range"), static_cast<double>(minMaxRange));
    root.insert(QStringLiteral("palette_classes"), static_cast<double>(paletteMatches));
    root.insert(QStringLiteral("restyled_pixels"), static_cast<double>(restyledPixels));
    root.insert(QStringLiteral("reuse_differences"), static_cast<double>(reuseDifferences));
    root.insert(QStringLiteral("bytes_read"), static_cast<double>(bytesRead));
    root.insert(QStringLiteral("bytes_limit"), static_cast<double>(bytesLimit));
    root.insert(QStringLiteral("warp_margin_pixels"), static_cast<double>(marginPixels));
    root.insert(QStringLiteral("default_stretch_none"), defaultStretchNone);
    writeOut(QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented)).trimmed());
  }

  return ok ? ExitOk : ExitRenderFailed;
}

// ---------------------------------------------------------------------------
// Mosaico: diagnostico sin ventana
// ---------------------------------------------------------------------------

/** Punto de mapa a pixel de una imagen ya renderizada (misma cuenta que MapCanvas). */
QPointF mapPointToImagePixel(const Rectangle &extent, const QSize &size, double x, double y)
{
  const double scale = std::min(static_cast<double>(size.width()) / extent.width(),
                                static_cast<double>(size.height()) / extent.height());
  const double offsetX = (size.width() - extent.width() * scale) / 2.0;
  const double offsetY = (size.height() - extent.height() * scale) / 2.0;
  return QPointF(offsetX + (x - extent.xMin()) * scale, offsetY + (extent.yMax() - y) * scale);
}

QColor imageColorAt(const QImage &image, const QPointF &point)
{
  const int x = std::clamp(static_cast<int>(std::lround(point.x())), 0, image.width() - 1);
  const int y = std::clamp(static_cast<int>(std::lround(point.y())), 0, image.height() - 1);
  return image.pixelColor(x, y);
}

bool imageColorClose(const QColor &left, const QColor &right, int tolerance)
{
  return std::abs(left.red() - right.red()) <= tolerance
         && std::abs(left.green() - right.green()) <= tolerance
         && std::abs(left.blue() - right.blue()) <= tolerance;
}

/** Muestra del bloque central de una hoja, leida del archivo original. */
struct TileCenterSample
{
  bool valid = false;
  bool uniform = false;
  QColor color;
};

TileCenterSample readTileCenterSample(RasterLayer &tile)
{
  TileCenterSample sample;
  GDALDatasetH dataset = tile.datasetHandle();
  if (!dataset || tile.bandCount() < 3)
    return sample;

  for (int band = 1; band <= 3; ++band)
  {
    if (GDALGetRasterDataType(GDALGetRasterBand(dataset, band)) != GDT_Byte)
      return sample;
  }

  const int block = std::min({4, tile.width(), tile.height()});
  if (block <= 0)
    return sample;

  const int x = tile.width() / 2 - block / 2;
  const int y = tile.height() / 2 - block / 2;

  int bands[3] = {1, 2, 3};
  std::vector<unsigned char> buffer(static_cast<size_t>(block) * static_cast<size_t>(block) * 3);
  if (GDALDatasetRasterIO(dataset, GF_Read, x, y, block, block, buffer.data(), block, block, GDT_Byte, 3,
                          bands, 0, 0, 0)
      != CE_None)
    return sample;

  qint64 sum[3] = {0, 0, 0};
  int minimum[3] = {255, 255, 255};
  int maximum[3] = {0, 0, 0};
  const int count = block * block;
  // GDALDatasetRasterIO entrega las bandas APILADAS (plano 0 completo, plano 1,
  // plano 2), no entrelazadas por pixel.
  for (int pixel = 0; pixel < count; ++pixel)
  {
    for (int channel = 0; channel < 3; ++channel)
    {
      const int value = buffer[static_cast<size_t>(channel) * static_cast<size_t>(count)
                               + static_cast<size_t>(pixel)];
      sum[channel] += value;
      minimum[channel] = std::min(minimum[channel], value);
      maximum[channel] = std::max(maximum[channel], value);
    }
  }

  sample.color = QColor(static_cast<int>(sum[0] / count), static_cast<int>(sum[1] / count),
                        static_cast<int>(sum[2] / count));
  sample.uniform = (maximum[0] - minimum[0] <= 2) && (maximum[1] - minimum[1] <= 2)
                   && (maximum[2] - minimum[2] <= 2);
  sample.valid = true;
  return sample;
}

/**
 * Diagnostico del mosaico (sin ventana).
 *
 * Comprueba lo que una medida de rendimiento no ve: que estan todas las hojas,
 * que la union de extensiones es la que dicta GDAL, que cada hoja se dibuja en
 * su sitio y que dos hojas contiguas no dejan costura.
 */
int checkMosaic(const QStringList &layerPaths, const QSize &size, bool asJson,
                const MosaicReplicaOptions &replicaOptions)
{
  if (layerPaths.isEmpty())
  {
    writeErr(QStringLiteral("Se necesita al menos una hoja, por ejemplo:"));
    writeErr(QStringLiteral("  minigis --check-mosaic -l data/sample/mosaico/hoja_1_1.tif -l "
                            "data/sample/mosaico/hoja_1_2.tif"));
    return ExitUsage;
  }

  std::vector<std::shared_ptr<RasterLayer>> tiles;
  tiles.reserve(static_cast<size_t>(layerPaths.size()));
  for (const QString &path : layerPaths)
  {
    if (!QFileInfo::exists(path))
    {
      writeErr(QStringLiteral("No existe el archivo: %1").arg(QDir::toNativeSeparators(path)));
      return ExitFileNotFound;
    }

    Error error;
    const std::shared_ptr<RasterLayer> tile = RasterLayer::open(path, &error);
    if (!tile)
    {
      writeErr(error.toText());
      return ExitOpenFailed;
    }
    tiles.push_back(tile);
  }

  const std::shared_ptr<RasterMosaic> mosaic = RasterMosaic::create(4326);
  for (const std::shared_ptr<RasterLayer> &tile : tiles)
  {
    Error error;
    if (!mosaic->addTile(tile, &error))
    {
      writeErr(error.toText());
      return ExitOpenFailed;
    }
  }

  bool ok = true;
  QJsonArray jsonChecks;
  const auto check = [&ok, &jsonChecks, asJson](const QString &name, bool passed, const QString &detail,
                                                const QJsonObject &values = QJsonObject()) {
    writeOut(QStringLiteral("%1 %2%3")
               .arg(passed ? QStringLiteral("OK  ") : QStringLiteral("FALLO"))
               .arg(name, detail.isEmpty() ? QString() : QStringLiteral(" — ") + detail));
    if (!passed)
      ok = false;

    if (asJson)
    {
      QJsonObject entry;
      entry.insert(QStringLiteral("name"), name);
      entry.insert(QStringLiteral("ok"), passed);
      entry.insert(QStringLiteral("detail"), detail);
      if (!values.isEmpty())
        entry.insert(QStringLiteral("values"), values);
      jsonChecks.append(entry);
    }
  };

  const QColor background(248, 248, 244);

  /** Deja en -V lo que hizo cada cuadro: es la unica forma de ver el descarte. */
  const auto logFrame = [](const MapCanvas &frameCanvas, const char *label) {
    const RasterRenderer::FrameStats &stats = frameCanvas.rasterFrameStats();
    logVerbose(QStringLiteral("cuadro %1: %2 ms, %3 hojas leidas de %4 visibles, %5 warps, %6 MB, %7 px")
                 .arg(QString::fromLatin1(label))
                 .arg(frameCanvas.lastRenderMilliseconds())
                 .arg(stats.tilesRead)
                 .arg(stats.tilesVisible)
                 .arg(stats.warpsCreated)
                 .arg(QString::number(static_cast<double>(stats.bytesRead) / (1024.0 * 1024.0), 'f', 2))
                 .arg(stats.pixelsDrawn));
  };

  // 1) Todas las hojas estan registradas.
  check(QStringLiteral("todas las hojas estan en el mosaico"), mosaic->tileCount() == tiles.size(),
        QStringLiteral("%1 de %2 hojas").arg(mosaic->tileCount()).arg(tiles.size()));

  // 2) La extension union es la que dicta GDAL (una hoja por una), con tolerancia
  //    de un pixel del lienzo.
  Rectangle expectedExtent;
  for (const std::shared_ptr<RasterLayer> &tile : tiles)
    expectedExtent.combine(tile->extentInEpsg(4326));

  const Rectangle mosaicExtent = mosaic->extentInEpsg(4326);
  const double pixelSize = std::max(mosaicExtent.width() / std::max(1, size.width()),
                                    mosaicExtent.height() / std::max(1, size.height()));
  const double extentError =
    std::max({std::abs(mosaicExtent.xMin() - expectedExtent.xMin()),
              std::abs(mosaicExtent.yMin() - expectedExtent.yMin()),
              std::abs(mosaicExtent.xMax() - expectedExtent.xMax()),
              std::abs(mosaicExtent.yMax() - expectedExtent.yMax())})
    / pixelSize;
  check(QStringLiteral("la extension union coincide con GDAL"), extentError <= 1.0,
        QStringLiteral("error %1 px").arg(QString::number(extentError, 'f', 2)),
        QJsonObject {{QStringLiteral("extent_error_px"), roundedForJson(extentError)}});

  // La replica se prepara ANTES de dibujar la union: es el camino que usa la
  // aplicacion para la vista de pais, y evita dibujar cientos de hojas por el
  // camino de detalle (que solo se usa con pocas hojas en pantalla).
  MosaicReplicaState replicaState;
  if (replicaOptions.enabled)
  {
    const auto progressSink = [](int percent, const QString &message) {
      logVerbose(QStringLiteral("replica %1 %: %2").arg(percent).arg(message));
      return true;
    };

    replicaState = MosaicReplica::prepare(*mosaic, 4326, replicaOptions, progressSink);
    if (replicaState.available)
      mosaic->setReplica(replicaState.path, replicaState.pixelSize, replicaState.pixels);
  }
  else
  {
    replicaState.message = QStringLiteral("Replica desactivada (--no-mosaic-replica).");
  }
  // 3) Cada hoja se dibuja en su sitio: se lee el bloque central de la hoja y se
  //    compara con el pixel del lienzo en ese punto del mapa.
  MapCanvas canvas;
  canvas.setDestinationEpsg(4326);
  canvas.resize(size);
  canvas.addMosaic(mosaic, false);
  canvas.setExtent(mosaicExtent);
  logVerbose(QStringLiteral("mosaico: %1 hojas, visible=%2, extension=%3; lienzo=%4")
               .arg(mosaic->tileCount())
               .arg(mosaic->isVisible() ? QStringLiteral("si") : QStringLiteral("no"))
               .arg(mosaic->extentInEpsg(4326).toString(), canvas.extent().toString()));
  const QImage image = canvas.renderToImage(size);
  if (g_verbose)
    image.save(QStringLiteral("build/debug_union.png"));
  const Rectangle view = canvas.extent();
  logFrame(canvas, "union");

  const RasterRenderer::FrameStats unionStats = canvas.rasterFrameStats();

  const int step = std::max(1, mosaic->tileCount() / 8);
  const auto countPlacedTiles = [&](const QImage &frame, const Rectangle &frameView, int *placed,
                                    int *checked, double *worstDelta) {
    *placed = 0;
    *checked = 0;
    *worstDelta = 0.0;

    for (int index = 0; index < mosaic->tileCount(); index += step)
    {
      const std::shared_ptr<RasterLayer> tile = mosaic->tile(index);
      if (!tile)
        continue;

      const TileCenterSample sample = readTileCenterSample(*tile);
      if (!sample.valid)
        continue;

      const double *geoTransform = tile->geoTransform();
      const double mapX = geoTransform[0] + (tile->width() / 2.0) * geoTransform[1]
                          + (tile->height() / 2.0) * geoTransform[2];
      const double mapY = geoTransform[3] + (tile->width() / 2.0) * geoTransform[4]
                          + (tile->height() / 2.0) * geoTransform[5];

      double longitude = 0.0;
      double latitude = 0.0;
      if (!transformRasterPointTo4326(*tile, mapX, mapY, &longitude, &latitude))
        continue;

      const QPointF pixel = mapPointToImagePixel(frameView, size, longitude, latitude);
      if (!QRectF(0.0, 0.0, size.width(), size.height()).contains(pixel))
        continue;

      const QColor drawn = imageColorAt(frame, pixel);
      ++(*checked);

      if (sample.uniform)
      {
        // Bloque de color plano (fixture): el color tiene que ser ese.
        const int delta = std::max({std::abs(drawn.red() - sample.color.red()),
                                    std::abs(drawn.green() - sample.color.green()),
                                    std::abs(drawn.blue() - sample.color.blue())});
        *worstDelta = std::max(*worstDelta, static_cast<double>(delta));
        if (delta <= 2)
          ++(*placed);
      }
      else if (!imageColorClose(drawn, background, 3))
      {
        // Imagen real: se comprueba que ahi hay imagen y no el fondo del lienzo.
        ++(*placed);
      }
    }
  };

  int placed = 0;
  int placedChecked = 0;
  double worstDelta = 0.0;
  countPlacedTiles(image, view, &placed, &placedChecked, &worstDelta);
  check(QStringLiteral("cada hoja se dibuja en su sitio"),
        placedChecked > 0 && placed == placedChecked,
        QStringLiteral("%1 de %2 muestras, peor diferencia %3")
          .arg(placed)
          .arg(placedChecked)
          .arg(worstDelta, 0, 'f', 0),
        QJsonObject {{QStringLiteral("tiles_placed"), placed},
                     {QStringLiteral("tiles_checked"), placedChecked},
                     {QStringLiteral("worst_delta"), roundedForJson(worstDelta)}});

  // 4) Sin costuras: se encuadra una franja a caballo entre dos hojas contiguas
  //    y no puede aparecer ni un pixel del fondo del lienzo (un hueco en la
  //    union se ve exactamente asi).
  //
  //    La contigüidad se busca en la rejilla ORIGINAL de las hojas: en el SRC del
  //    lienzo estan giradas y sus envolventes ya no comparten borde exacto, asi
  //    que comparar extensiones reproyectadas no encontraria ninguna pareja.
  Rectangle seamStrip;
  int seamA = -1;
  int seamB = -1;
  bool sideBySide = false;
  double seamLongitude = 0.0;
  double seamLatitude = 0.0;
  const std::vector<Rectangle> &extents4326 = mosaic->tileExtents(4326);

  for (int a = 0; a < static_cast<int>(tiles.size()) && !seamStrip.isValid(); ++a)
  {
    for (int b = a + 1; b < static_cast<int>(tiles.size()); ++b)
    {
      const Rectangle first = tiles[static_cast<size_t>(a)]->extent();
      const Rectangle second = tiles[static_cast<size_t>(b)]->extent();
      if (!first.isValid() || !second.isValid())
        continue;

      const double tolerance = 1e-6 * std::max(first.width(), first.height());
      const double verticalOverlap =
        std::min(first.yMax(), second.yMax()) - std::max(first.yMin(), second.yMin());
      const double horizontalOverlap =
        std::min(first.xMax(), second.xMax()) - std::max(first.xMin(), second.xMin());

      double seamX = 0.0;
      double seamY = 0.0;
      bool found = false;

      // Lado a lado (cualquiera de los dos ordenes).
      if (verticalOverlap >= 0.5 * std::min(first.height(), second.height())
          && std::abs(first.xMax() - second.xMin()) <= tolerance)
      {
        seamX = first.xMax();
        seamY = (std::max(first.yMin(), second.yMin()) + std::min(first.yMax(), second.yMax())) / 2.0;
        found = true;
        sideBySide = true;
      }
      else if (verticalOverlap >= 0.5 * std::min(first.height(), second.height())
               && std::abs(second.xMax() - first.xMin()) <= tolerance)
      {
        seamX = second.xMax();
        seamY = (std::max(first.yMin(), second.yMin()) + std::min(first.yMax(), second.yMax())) / 2.0;
        found = true;
        sideBySide = true;
      }
      // Apiladas (una encima de la otra).
      else if (horizontalOverlap >= 0.5 * std::min(first.width(), second.width())
               && std::abs(first.yMin() - second.yMax()) <= tolerance)
      {
        seamY = first.yMin();
        seamX = (std::max(first.xMin(), second.xMin()) + std::min(first.xMax(), second.xMax())) / 2.0;
        found = true;
        sideBySide = false;
      }
      else if (horizontalOverlap >= 0.5 * std::min(first.width(), second.width())
               && std::abs(second.yMin() - first.yMax()) <= tolerance)
      {
        seamY = second.yMin();
        seamX = (std::max(first.xMin(), second.xMin()) + std::min(first.xMax(), second.xMax())) / 2.0;
        found = true;
        sideBySide = false;
      }

      if (!found)
        continue;

      double longitude = 0.0;
      double latitude = 0.0;
      if (!transformRasterPointTo4326(*tiles[static_cast<size_t>(a)], seamX, seamY, &longitude, &latitude))
        continue;

      // Franja pequena alrededor del punto medio de la costura: honda dentro de
      // las dos hojas, para que no entre el borde exterior de la union.
      const Rectangle &first4326 = extents4326[static_cast<size_t>(a)];
      const double halfWidth = 0.05 * first4326.width();
      const double halfHeight = 0.05 * first4326.height();
      if (halfWidth <= 0.0 || halfHeight <= 0.0)
        continue;

      seamStrip = Rectangle(longitude - halfWidth, latitude - halfHeight, longitude + halfWidth,
                            latitude + halfHeight);
      seamLongitude = longitude;
      seamLatitude = latitude;
      seamA = a;
      seamB = b;
      break;
    }
  }

  if (!seamStrip.isValid() || seamA < 0)
  {
    check(QStringLiteral("sin costuras entre hojas contiguas"), true,
          QStringLiteral("OMITIDA: no hay hojas contiguas"));
  }
  else
  {
    MapCanvas seamCanvas;
    seamCanvas.setDestinationEpsg(4326);
    seamCanvas.resize(size);
    seamCanvas.addMosaic(mosaic, false);
    seamCanvas.setExtent(seamStrip);
    const QImage seamImage = seamCanvas.renderToImage(size);
    logFrame(seamCanvas, "costura");

    qint64 backgroundPixels = 0;
    const QPointF seamPixel = mapPointToImagePixel(seamImage.isNull() ? seamStrip : seamCanvas.extent(),
                                                   size, seamLongitude, seamLatitude);
    const int seamCenterX = std::clamp(static_cast<int>(std::lround(seamPixel.x())), 0, size.width() - 1);
    const int seamCenterY = std::clamp(static_cast<int>(std::lround(seamPixel.y())), 0, size.height() - 1);

    // Se cuenta solo una banda de +-2 px sobre la linea de union: es donde un
    // hueco se ve; el resto de la franja es imagen de las dos hojas.
    for (int y = 2; y < seamImage.height() - 2; ++y)
    {
      for (int x = 2; x < seamImage.width() - 2; ++x)
      {
        if (sideBySide)
        {
          if (std::abs(x - seamCenterX) > 2)
            continue;
        }
        else if (std::abs(y - seamCenterY) > 2)
        {
          continue;
        }

        if (imageColorClose(seamImage.pixelColor(x, y), background, 2))
          ++backgroundPixels;
      }
    }

    QJsonArray seamTiles;
    seamTiles.append(mosaic->tile(seamA)->name());
    seamTiles.append(mosaic->tile(seamB)->name());

    check(QStringLiteral("sin costuras entre hojas contiguas"), backgroundPixels == 0,
          QStringLiteral("%1 pixeles de fondo entre las hojas %2 y %3 (%4)")
            .arg(backgroundPixels)
            .arg(seamA + 1)
            .arg(seamB + 1)
            .arg(sideBySide ? QStringLiteral("lado a lado") : QStringLiteral("apiladas")),
          QJsonObject {{QStringLiteral("seam_background_pixels"), backgroundPixels},
                       {QStringLiteral("seam_tiles"), seamTiles}});
  }

  // 5) Replica piramidal: se construye (o se reutiliza) y reproduce el mosaico.

  check(QStringLiteral("la replica del mosaico esta disponible"), replicaState.available,
        replicaState.available
          ? QStringLiteral("%1x%2, %3 MB, %4 niveles, %5")
              .arg(replicaState.pixels.width())
              .arg(replicaState.pixels.height())
              .arg(QString::number(replicaState.bytes / (1024.0 * 1024.0), 'f', 1))
              .arg(replicaState.levels)
              .arg(replicaState.rebuilt ? QStringLiteral("construida") : QStringLiteral("reutilizada"))
          : replicaState.message,
        QJsonObject {{QStringLiteral("replica_reused"), replicaState.reused},
                     {QStringLiteral("replica_rebuilt"), replicaState.rebuilt},
                     {QStringLiteral("replica_pixels_x"), replicaState.pixels.width()},
                     {QStringLiteral("replica_pixels_y"), replicaState.pixels.height()},
                     {QStringLiteral("replica_bytes"), static_cast<double>(replicaState.bytes)},
                     {QStringLiteral("replica_pixel_size"), roundedForJson(replicaState.pixelSize)}});

  if (replicaState.available)
  {
    // La replica se dibuja como un raster mas: se comprueba que cada hoja sigue
    // en su sitio leyendola a ella.
    MapCanvas replicaCanvas;
    replicaCanvas.setDestinationEpsg(4326);
    replicaCanvas.resize(size);
    replicaCanvas.addMosaic(mosaic, false);
    replicaCanvas.setExtent(mosaicExtent);
    const QImage replicaImage = replicaCanvas.renderToImage(size);
    logFrame(replicaCanvas, "replica");

    int replicaMatches = 0;
    int replicaChecked = 0;
    double replicaWorstDelta = 0.0;
    countPlacedTiles(replicaImage, replicaCanvas.extent(), &replicaMatches, &replicaChecked, &replicaWorstDelta);
    check(QStringLiteral("la replica reproduce las hojas"),
          replicaChecked > 0 && replicaMatches == replicaChecked,
          QStringLiteral("%1 de %2 muestras, peor diferencia %3")
            .arg(replicaMatches)
            .arg(replicaChecked)
            .arg(replicaWorstDelta, 0, 'f', 0),
          QJsonObject {{QStringLiteral("replica_matches"), replicaMatches},
                       {QStringLiteral("replica_checked"), replicaChecked}});

    // 6) Transicion replica/hojas: la comparacion se hace en la escala en la que
    //    el renderizador cambia de modo (pixel de lienzo del orden del de la
    //    replica). Comparando la vista de pais entera, la replica estaria
    //    ampliada decenas de veces y se mediria su desenfoque, no su encaje.
    const QSize compareSize(400, 300);
    Rectangle compareExtent = mosaicExtent;
    if (replicaState.pixelSize > 0.0)
    {
      const double width = std::min(mosaicExtent.width(), replicaState.pixelSize * compareSize.width() * 1.2);
      const double height = width * compareSize.height() / compareSize.width();
      if (width > 0.0 && height > 0.0)
      {
        compareExtent = Rectangle(mosaicExtent.centerX() - width / 2.0, mosaicExtent.centerY() - height / 2.0,
                                  mosaicExtent.centerX() + width / 2.0, mosaicExtent.centerY() + height / 2.0);
      }
    }

    MapCanvas replicaFrameCanvas;
    replicaFrameCanvas.setDestinationEpsg(4326);
    replicaFrameCanvas.resize(compareSize);
    replicaFrameCanvas.addMosaic(mosaic, false);
    replicaFrameCanvas.setExtent(compareExtent);
    const QImage replicaFrame = replicaFrameCanvas.renderToImage(compareSize);
    logFrame(replicaFrameCanvas, "replica transicion");

    const QString replicaPath = replicaState.path;
    const double replicaPixelSize = replicaState.pixelSize;
    const QSize replicaPixels = replicaState.pixels;
    mosaic->clearReplica();

    MapCanvas tilesFrameCanvas;
    tilesFrameCanvas.setDestinationEpsg(4326);
    tilesFrameCanvas.resize(compareSize);
    tilesFrameCanvas.addMosaic(mosaic, false);
    tilesFrameCanvas.setExtent(compareExtent);
    const QImage tilesFrame = tilesFrameCanvas.renderToImage(compareSize);
    logFrame(tilesFrameCanvas, "hojas transicion");

    mosaic->setReplica(replicaPath, replicaPixelSize, replicaPixels);

    qint64 changedPixels = 0;
    double differenceSum = 0.0;
    for (int y = 0; y < compareSize.height(); ++y)
    {
      for (int x = 0; x < compareSize.width(); ++x)
      {
        const QColor left = replicaFrame.pixelColor(x, y);
        const QColor right = tilesFrame.pixelColor(x, y);
        const int delta = std::max({std::abs(left.red() - right.red()), std::abs(left.green() - right.green()),
                                    std::abs(left.blue() - right.blue())});
        differenceSum += std::abs(left.red() - right.red()) + std::abs(left.green() - right.green())
                         + std::abs(left.blue() - right.blue());
        if (delta > 8)
          ++changedPixels;
      }
    }

    const qint64 comparePixels = static_cast<qint64>(compareSize.width()) * compareSize.height();
    const double changedRatio = static_cast<double>(changedPixels) / comparePixels;
    const double meanDifference = differenceSum / (comparePixels * 3.0);
    // La replica es una reduccion a 1/8 con JPEG y muestreo medio, y las hojas se
    // leen a resolucion completa: en una imagen real hay pixeles que cambian de
    // tono, no de sitio. La diferencia MEDIA es la senal de calidad; el porcentaje
    // solo tiene que detectar una replica mal encajada (que daria ~100 %).
    check(QStringLiteral("la replica y las hojas dan el mismo mapa"),
          changedRatio <= 0.20 && meanDifference <= 8.0,
          QStringLiteral("%1 % de pixeles distintos, diferencia media %2")
            .arg(QString::number(changedRatio * 100.0, 'f', 2), QString::number(meanDifference, 'f', 2)),
          QJsonObject {{QStringLiteral("replica_changed_ratio"), roundedForJson(changedRatio)},
                       {QStringLiteral("replica_mean_difference"), roundedForJson(meanDifference)}});

    // 12) Cache reutilizada: la segunda preparacion no reconstruye nada.
    const MosaicReplicaState second = MosaicReplica::prepare(*mosaic, 4326, replicaOptions, {});
    check(QStringLiteral("la segunda vez se reutiliza la cache de la replica"),
          second.available && second.reused && !second.rebuilt && second.path == replicaState.path,
          QStringLiteral("reutilizada=%1, construida=%2")
            .arg(second.reused ? QStringLiteral("si") : QStringLiteral("no"),
                 second.rebuilt ? QStringLiteral("si") : QStringLiteral("no")),
          QJsonObject {{QStringLiteral("second_reused"), second.reused},
                       {QStringLiteral("second_rebuilt"), second.rebuilt}});
  }

  // 7) Descarte: con la vista encima de una sola hoja solo se lee esa hoja. Si el
  //    renderizador pidiera la vista de las demas, el coste volveria a ser el de
  //    N capas sueltas.
  {
    MapCanvas oneTileCanvas;
    oneTileCanvas.setDestinationEpsg(4326);
    oneTileCanvas.resize(size);
    oneTileCanvas.addMosaic(mosaic, false);

    const std::vector<Rectangle> &extents4326 = mosaic->tileExtents(4326);
    int picked = -1;
    double bestArea = 0.0;
    for (int index = 0; index < static_cast<int>(extents4326.size()); ++index)
    {
      const Rectangle &candidate = extents4326[static_cast<size_t>(index)];
      const double area = candidate.width() * candidate.height();
      if (candidate.isValid() && area > bestArea)
      {
        bestArea = area;
        picked = index;
      }
    }

    if (picked >= 0)
    {
      // La vista se encuadra en el centro de la hoja y no en su extension
      // completa: el lienzo ajusta la escala al aspecto de la imagen, asi que
      // encuadrar la hoja entera dejaria ver tambien a la vecina.
      const Rectangle &tileExtent = extents4326[static_cast<size_t>(picked)];
      const double halfWidth = tileExtent.width() * 0.25;
      const double halfHeight = tileExtent.height() * 0.25;
      oneTileCanvas.setExtent(Rectangle(tileExtent.centerX() - halfWidth, tileExtent.centerY() - halfHeight,
                                        tileExtent.centerX() + halfWidth, tileExtent.centerY() + halfHeight));
      const QImage oneTileImage = oneTileCanvas.renderToImage(size);
      logFrame(oneTileCanvas, "una hoja");
      const RasterRenderer::FrameStats &oneTileStats = oneTileCanvas.rasterFrameStats();
      check(QStringLiteral("se descarta lo que no esta en la vista"),
            !oneTileImage.isNull() && oneTileStats.tilesRead == 1,
            QStringLiteral("%1 hojas leidas de %2 visibles")
              .arg(oneTileStats.tilesRead)
              .arg(oneTileStats.tilesVisible),
            QJsonObject {{QStringLiteral("tiles_read"), oneTileStats.tilesRead},
                         {QStringLiteral("tiles_visible"), oneTileStats.tilesVisible}});
    }
  }

  // 8) Nivel de detalle: un zoom pequeno (misma potencia de 2 de pixel) no
  //    rehace el warp de ninguna hoja. Es lo que hace fluido el gesto de zoom.
  {
    MapCanvas lodCanvas;
    lodCanvas.setDestinationEpsg(4326);
    lodCanvas.resize(size);
    lodCanvas.addMosaic(mosaic, false);

    lodCanvas.setExtent(mosaicExtent);
    const QImage firstFrame = lodCanvas.renderToImage(size);
    logFrame(lodCanvas, "lod 1");
    const int warpsFirst = lodCanvas.rasterFrameStats().warpsCreated;

    const Rectangle zoomed(mosaicExtent.centerX() - mosaicExtent.width() * 0.495,
                           mosaicExtent.centerY() - mosaicExtent.height() * 0.495,
                           mosaicExtent.centerX() + mosaicExtent.width() * 0.495,
                           mosaicExtent.centerY() + mosaicExtent.height() * 0.495);
    lodCanvas.setExtent(zoomed);
    const QImage secondFrame = lodCanvas.renderToImage(size);
    logFrame(lodCanvas, "lod 2");
    const int warpsSecond = lodCanvas.rasterFrameStats().warpsCreated;

    check(QStringLiteral("el zoom reutiliza los warps del nivel"),
          !firstFrame.isNull() && !secondFrame.isNull() && warpsSecond == 0,
          warpsFirst == 0 ? QStringLiteral("OMITIDA: el mosaico ya esta en el SRS del lienzo (no hay warps)")
                          : QStringLiteral("%1 warps en el primer cuadro, %2 en el zoom del 1 %")
                              .arg(warpsFirst)
                              .arg(warpsSecond),
          QJsonObject {{QStringLiteral("warps_first"), warpsFirst},
                       {QStringLiteral("warps_second"), warpsSecond}});
  }

  // 9) Lectura acotada: un cuadro no puede leer mas que su propio lienzo.
  {
    const qint64 byteLimit = static_cast<qint64>(size.width()) * size.height() * 3 * 4;
    check(QStringLiteral("lectura acotada al lienzo"), unionStats.bytesRead <= byteLimit,
          QStringLiteral("%1 MB por cuadro (limite %2 MB)")
            .arg(QString::number(unionStats.bytesRead / (1024.0 * 1024.0), 'f', 1),
                 QString::number(byteLimit / (1024.0 * 1024.0), 'f', 1)),
          QJsonObject {{QStringLiteral("bytes_read"), static_cast<double>(unionStats.bytesRead)},
                       {QStringLiteral("bytes_limit"), static_cast<double>(byteLimit)}});
  }

  // Una vista de detalle comun para las comprobaciones de cache: el centro de la
  // hoja mas grande. Se hace en vez de la union para que no cueste un cuadro de
  // pais por comprobacion.
  Rectangle detailExtent;
  double bestDetailArea = 0.0;
  for (const Rectangle &candidate : extents4326)
  {
    const double area = candidate.width() * candidate.height();
    if (candidate.isValid() && area > bestDetailArea)
    {
      bestDetailArea = area;
      detailExtent = candidate;
    }
  }
  if (detailExtent.isValid())
  {
    const double centerX = detailExtent.centerX();
    const double centerY = detailExtent.centerY();
    const double halfWidth = detailExtent.width() * 0.25;
    const double halfHeight = detailExtent.height() * 0.25;
    detailExtent = Rectangle(centerX - halfWidth, centerY - halfHeight, centerX + halfWidth, centerY + halfHeight);
  }

  const auto countDifferences = [](const QImage &left, const QImage &right, int tolerance) {
    return countVisibleDifferences(left, right, tolerance);
  };

  if (detailExtent.isValid())
  {
    // 10) Redibujado: cambiar la opacidad del mosaico cambia el cuadro sin mover
    //     la vista (la revision del mosaico es la llave de la cache de cuadro).
    MapCanvas restyleCanvas;
    restyleCanvas.setDestinationEpsg(4326);
    restyleCanvas.resize(size);
    restyleCanvas.addMosaic(mosaic, false);
    restyleCanvas.setExtent(detailExtent);
    const QImage beforeStyle = restyleCanvas.renderToImage(size);

    const RasterStyle originalStyle = mosaic->style();
    RasterStyle fadedStyle = originalStyle;
    fadedStyle.opacity = 40;
    mosaic->setStyle(fadedStyle);
    restyleCanvas.refreshMap();
    const QImage afterStyle = restyleCanvas.renderToImage(size);
    const qint64 restyledPixels = countDifferences(beforeStyle, afterStyle, 8);
    mosaic->setStyle(originalStyle);

    check(QStringLiteral("cambiar el estilo redibuja el mosaico"),
          restyledPixels > 0 && restyledPixels <= static_cast<qint64>(size.width()) * size.height(),
          QStringLiteral("%1 pixeles distintos").arg(restyledPixels),
          QJsonObject {{QStringLiteral("restyled_pixels"), restyledPixels}});

    // 11) Paneo reutilizado: desplazar el mapa sin cambiar de escala reutiliza el
    //     cuadro anterior y el resultado coincide con redibujar desde cero. La
    //     tolerancia cubre el remuestreo: al desplazar, la ventana de origen de
    //     cada hoja cambia de fase y un borde de alto contraste puede caer en un
    //     pixel distinto (con el fixture, de colores planos, el resultado es exacto).
    const QSize panSize(640, 640);
    MapCanvas panCanvas;
    panCanvas.setDestinationEpsg(4326);
    panCanvas.resize(panSize);
    panCanvas.addMosaic(mosaic, false);
    panCanvas.setExtent(detailExtent);
    const QImage beforePan = panCanvas.renderToImage(panSize);

    // El desplazamiento se calcula sobre la extension YA ajustada a la rejilla
    // de pixeles (`panCanvas.extent()`), no sobre la pedida: si no, el arrastre
    // cae en una fraccion de pixel y la franja copiada queda desalineada.
    const Rectangle currentExtent = panCanvas.extent();
    const double unitsPerPixel = panCanvas.mapUnitsPerPixel();
    const Rectangle panned(currentExtent.xMin() + 4.0 * unitsPerPixel,
                           currentExtent.yMin() + 3.0 * unitsPerPixel,
                           currentExtent.xMax() + 4.0 * unitsPerPixel,
                           currentExtent.yMax() + 3.0 * unitsPerPixel);
    panCanvas.setExtent(panned);
    const QImage reusedFrame = panCanvas.renderToImage(panSize);
    const bool reused = panCanvas.lastFrameReused();
    const Rectangle firstExtent = panCanvas.extent();

    // Mismo encuadre, dibujado entero: la cache se descarta a proposito.
    panCanvas.refreshMap();
    const QImage redrawnFrame = panCanvas.renderToImage(panSize);
    const Rectangle secondExtent = panCanvas.extent();
    if (firstExtent != secondExtent)
      logVerbose(QStringLiteral("paneo: la extension cambio entre cuadros: %1 -> %2")
                   .arg(firstExtent.toString(), secondExtent.toString()));

    const qint64 panDifferences = countDifferences(reusedFrame, redrawnFrame, 8);
    const qint64 panLimit =
      std::max<qint64>(1, static_cast<qint64>(panSize.width()) * panSize.height() / 1000);
    if (g_verbose)
    {
      logVerbose(QStringLiteral("paneo: %1 -> %2, reutilizado en %3 ms, %4 pixeles distintos (limite %5)")
                   .arg(currentExtent.toString(), panCanvas.extent().toString())
                   .arg(panCanvas.lastReuseMilliseconds())
                   .arg(panDifferences)
                   .arg(panLimit));
    }

    check(QStringLiteral("el paneo reutilizado coincide con el redibujado"),
          reused && !beforePan.isNull() && panDifferences >= 0 && panDifferences <= panLimit,
          QStringLiteral("reutilizado=%1, %2 pixeles distintos de %3")
            .arg(reused ? QStringLiteral("si") : QStringLiteral("no"))
            .arg(panDifferences)
            .arg(panSize.width() * panSize.height()),
          QJsonObject {{QStringLiteral("frame_reused"), reused},
                       {QStringLiteral("pan_differences"), panDifferences}});
  }

  // 14) Presupuesto de cuadro en cuatro escalas (de pais a detalle). Con la
  //     replica lista, ninguna vista debe superar el presupuesto: es la puerta
  //     de rendimiento que se puede ejecutar con el conjunto real.
  {
    int budgetMs = qEnvironmentVariableIntValue("MINIGIS_MOSAIC_BUDGET_MS");
    if (budgetMs <= 0)
      budgetMs = 250;

    const QSize viewSize(1200, 800);
    qint64 worstMs = 0;
    int worstLevel = 0;
    for (int level = 0; level < 4; ++level)
    {
      const double factor = std::pow(4.0, level);
      const double width = mosaicExtent.width() / factor;
      const double height = mosaicExtent.height() / factor;
      const Rectangle view(mosaicExtent.centerX() - width / 2.0, mosaicExtent.centerY() - height / 2.0,
                           mosaicExtent.centerX() + width / 2.0, mosaicExtent.centerY() + height / 2.0);

      MapCanvas budgetCanvas;
      budgetCanvas.setDestinationEpsg(4326);
      budgetCanvas.resize(viewSize);
      budgetCanvas.addMosaic(mosaic, false);
      budgetCanvas.setExtent(view);
      budgetCanvas.renderToImage(viewSize);

      // El primer cuadro de una escala crea los warps; lo que se mide es moverse
      // a esa escala (que es lo que hace el usuario), no el primer cuadro.
      qint64 ms = 0;
      for (int panStep = 1; panStep <= 2; ++panStep)
      {
        const double offset = 0.01 * width * (panStep == 1 ? 1.0 : -1.0);
        budgetCanvas.setExtent(Rectangle(view.xMin() + offset, view.yMin(), view.xMax() + offset, view.yMax()));
        budgetCanvas.renderToImage(viewSize);
        ms = std::max(ms, budgetCanvas.lastRenderMilliseconds());
      }

      if (ms > worstMs)
      {
        worstMs = ms;
        worstLevel = level;
      }
    }

    check(QStringLiteral("el cuadro cabe en el presupuesto de rendimiento"), worstMs <= budgetMs,
          QStringLiteral("peor cuadro %1 ms en la escala 1/%2 (limite %3)")
            .arg(worstMs)
            .arg(std::pow(4.0, worstLevel), 0, 'f', 0)
            .arg(budgetMs),
          QJsonObject {{QStringLiteral("worst_frame_ms"), static_cast<double>(worstMs)},
                       {QStringLiteral("budget_ms"), budgetMs}});
  }

  if (asJson)
  {
    QJsonObject mosaicJson;
    mosaicJson.insert(QStringLiteral("name"), mosaic->name());
    mosaicJson.insert(QStringLiteral("tiles"), mosaic->tileCount());
    QJsonArray extentArray;
    for (double value : {mosaicExtent.xMin(), mosaicExtent.yMin(), mosaicExtent.xMax(), mosaicExtent.yMax()})
      extentArray.append(roundedForJson(value));
    mosaicJson.insert(QStringLiteral("extent"), extentArray);
    mosaicJson.insert(QStringLiteral("crs"), 4326);

    QJsonObject root;
    root.insert(QStringLiteral("ok"), ok);
    root.insert(QStringLiteral("mosaic"), mosaicJson);
    root.insert(QStringLiteral("checks"), jsonChecks);
    writeOut(QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented)).trimmed());
  }

  return ok ? ExitOk : ExitRenderFailed;
}

/** Construye el almacen indexado de una capa para los modos sin ventana. */
void attachGeometryStore(const std::shared_ptr<VectorLayer> &layer, int destinationEpsg, bool enabled){
  if (!enabled || !layer)
    return;

  qint64 buildMs = 0;
  QString modeName;
  QString error;
  const std::shared_ptr<GeometryStore> store = buildGeometryStore(layer, destinationEpsg, &buildMs, &modeName, &error);

  if (store)
  {
    layer->setGeometryStore(store);
    const GeometryStore::Stats stats = store->stats();
    logVerbose(QStringLiteral("almacen (%1): %2 elementos, %3 vertices, %4 niveles, %5 ms")
                 .arg(modeName)
                 .arg(stats.features)
                 .arg(stats.vertices)
                 .arg(stats.cachedLevels)
                 .arg(buildMs));
  }
  else
  {
    logVerbose(QStringLiteral("sin almacen indexado (%1); se usara la lectura directa").arg(error));
  }
}

/** Valor de un campo de un resultado de Identificar, por nombre. */
QString identifyFieldValue(const IdentifyResult &result, int hitIndex, const QString &field)
{
  if (hitIndex < 0 || hitIndex >= result.hits.size())
    return {};

  const IdentifyHit &hit = result.hits[hitIndex];
  const QVector<VectorLayer::FieldInfo> &fields = hit.layer->fields();
  for (int i = 0; i < fields.size() && i < hit.values.size(); ++i)
  {
    if (fields.at(i).name.compare(field, Qt::CaseInsensitive) == 0)
      return hit.values.at(i);
  }
  return {};
}

/**
 * Consulta puntual sin ventana (--identify-at). Abre las capas vectoriales,
 * construye el almacen (como los demas modos sin ventana), fija la extension y
 * llama al mismo motor que usa el clic.
 */
/**
 * Ejecuta Identificar sobre un lienzo ya cargado y aplica la seleccion del primer
 * resultado. Resuelve el alcance igual que --identify-at y --snapshot (todas las
 * visibles o una capa concreta) y deja el resalte listo para el cuadro.
 * Devuelve false con `error` si la capa pedida no existe o la escala no vale.
 */
bool identifyOnCanvas(MapCanvas &canvas, const QPointF &mapPoint, int radiusPixels,
                      const QString &layerName, int destinationEpsg,
                      IdentifyResult *result, QString *error)
{
  if (!result)
    return false;

  const double unitsPerPixel = canvas.mapUnitsPerPixel();
  if (!(unitsPerPixel > 0.0))
  {
    *error = QStringLiteral("No se pudo calcular la escala del lienzo; indica --extent y --size.");
    return false;
  }

  std::vector<std::shared_ptr<VectorLayer>> layers;
  std::shared_ptr<VectorLayer> priority;
  const QString wanted = layerName.trimmed();

  if (!wanted.isEmpty())
  {
    for (const std::shared_ptr<VectorLayer> &layer : canvas.layers())
    {
      if (layer && layer->name().compare(wanted, Qt::CaseInsensitive) == 0)
      {
        if (priority)
        {
          *error = QStringLiteral("El nombre «%1» es ambiguo: hay varias capas con ese nombre.").arg(wanted);
          return false;
        }
        priority = layer;
      }
    }

    if (!priority)
    {
      QStringList available;
      for (const std::shared_ptr<VectorLayer> &layer : canvas.layers())
        available << layer->name();
      *error = QStringLiteral("No hay ninguna capa llamada «%1». Capas: %2")
                 .arg(wanted, available.join(QStringLiteral(", ")));
      return false;
    }

    layers.push_back(priority);
  }
  else
  {
    for (const std::shared_ptr<VectorLayer> &layer : canvas.layers())
    {
      if (layer && layer->isVisible())
        layers.push_back(layer);
    }
  }

  IdentifyRequest request;
  request.mapPoint = mapPoint;
  request.destinationEpsg = destinationEpsg;
  request.layers = layers;
  request.priorityLayer = priority;
  request.options.tolerance = radiusPixels * unitsPerPixel;

  *result = identifyAtPoint(request);

  // El primer resultado es el objeto seleccionado: el resalte se dibuja en el
  // siguiente render (o en la captura).
  if (!result->hits.isEmpty())
    canvas.setSelectedFeature(result->hits.first().layer, result->hits.first().fid);

  return true;
}

int runIdentifyAt(const QStringList &layerPaths, const QPointF &mapPoint, int radiusPixels,
                  const QString &layerName, const Rectangle &requestedExtent, const QSize &size,
                  int destinationEpsg, bool asJson)
{
  if (layerPaths.isEmpty())
  {
    writeErr(QStringLiteral("Se necesita al menos una capa vectorial: "
                            "minigis --identify-at x,y -l capa.shp"));
    return ExitNoLayers;
  }

  MapCanvas canvas;
  canvas.setDestinationEpsg(destinationEpsg);
  canvas.resize(size);

  for (const QString &path : layerPaths)
  {
    if (!sourceExists(path))
    {
      writeErr(QStringLiteral("No existe el archivo: %1").arg(QDir::toNativeSeparators(path)));
      return ExitFileNotFound;
    }

    Error listError;
    PgFailure listFailure = PgFailure::None;
    const QStringList names = VectorLayer::layerNames(path, &listError, &listFailure);
    if (names.isEmpty())
    {
      if (PgSource::looksLike(path))
      {
        if (!listError.isEmpty())
          writeErr(listError.toText());
        return listFailure == PgFailure::None ? ExitOpenFailed : exitCodeForPgFailure(listFailure);
      }
      logVerbose(QStringLiteral("%1 no es vectorial; se omite").arg(QDir::toNativeSeparators(path)));
      continue;
    }

    for (int index = 0; index < names.size(); ++index)
    {
      Error error;
      PgFailure layerFailure = PgFailure::None;
      const std::shared_ptr<VectorLayer> layer =
        VectorLayer::open(path, index, &error, &layerFailure);
      if (!layer)
      {
        writeErr(error.toText());
        return layerFailure == PgFailure::None ? ExitOpenFailed
                                               : exitCodeForPgFailure(layerFailure);
      }

      attachGeometryStore(layer, destinationEpsg, true);
      canvas.addLayer(layer, false);
    }
  }

  if (canvas.layers().empty())
  {
    writeErr(QStringLiteral("No hay capas vectoriales que identificar."));
    return ExitNoLayers;
  }

  if (requestedExtent.isValid())
    canvas.setExtent(requestedExtent);
  else
    canvas.zoomToFullExtent();

  IdentifyResult result;
  QString identifyError;
  if (!identifyOnCanvas(canvas, mapPoint, radiusPixels, layerName, destinationEpsg, &result,
                        &identifyError))
  {
    writeErr(identifyError);
    return ExitUsage;
  }

  const double unitsPerPixel = canvas.mapUnitsPerPixel();

  if (asJson)
  {
    QString scopeLayer;
    if (!layerName.trimmed().isEmpty())
    {
      for (const std::shared_ptr<VectorLayer> &layer : canvas.layers())
      {
        if (layer && layer->name().compare(layerName.trimmed(), Qt::CaseInsensitive) == 0)
          scopeLayer = layer->name();
      }
    }

    QJsonObject query;
    query.insert(QStringLiteral("x"), mapPoint.x());
    query.insert(QStringLiteral("y"), mapPoint.y());
    query.insert(QStringLiteral("epsg"), destinationEpsg);
    query.insert(QStringLiteral("radius_px"), radiusPixels);
    query.insert(QStringLiteral("radius_map_units"), result.tolerance);
    query.insert(QStringLiteral("scope"),
                 layerName.trimmed().isEmpty() ? QStringLiteral("all") : QStringLiteral("layer"));
    query.insert(QStringLiteral("layer"),
                 scopeLayer.isEmpty() ? QJsonValue() : QJsonValue(scopeLayer));

    QJsonArray hits;
    for (const IdentifyHit &hit : result.hits)
    {
      QJsonObject object;
      object.insert(QStringLiteral("layer"), hit.layer->name());
      object.insert(QStringLiteral("container"), QFileInfo(hit.layer->sourcePath()).fileName());
      object.insert(QStringLiteral("fid"), static_cast<double>(hit.fid));
      object.insert(QStringLiteral("geometry"), hit.layer->geometryTypeName());
      object.insert(QStringLiteral("inside"), hit.inside);
      object.insert(QStringLiteral("distance_map_units"), hit.distance);
      object.insert(QStringLiteral("distance_px"), hit.distance / unitsPerPixel);

      QJsonObject fields;
      const QVector<VectorLayer::FieldInfo> &infos = hit.layer->fields();
      for (int i = 0; i < infos.size() && i < hit.values.size(); ++i)
        fields.insert(infos.at(i).name, hit.values.at(i));
      object.insert(QStringLiteral("fields"), fields);

      hits.append(object);
    }

    QJsonObject root;
    root.insert(QStringLiteral("query"), query);
    root.insert(QStringLiteral("hit_count"), result.hits.size());
    root.insert(QStringLiteral("hits"), hits);
    root.insert(QStringLiteral("layers_searched"), result.stats.layersSearched);
    root.insert(QStringLiteral("candidates_tested"), static_cast<double>(result.stats.candidatesTested));
    root.insert(QStringLiteral("features_read"), static_cast<double>(result.stats.featuresRead));
    root.insert(QStringLiteral("elapsed_ms"), static_cast<double>(result.stats.elapsedMs));
    root.insert(QStringLiteral("truncated"), result.truncated);

    // El objeto seleccionado es el primero de los resultados (o null).
    if (!result.hits.isEmpty())
    {
      QJsonObject selection;
      selection.insert(QStringLiteral("layer"), result.hits.first().layer->name());
      selection.insert(QStringLiteral("fid"), static_cast<double>(result.hits.first().fid));
      root.insert(QStringLiteral("selection"), selection);
    }
    else
    {
      root.insert(QStringLiteral("selection"), QJsonValue());
    }

    writeOut(QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented)).trimmed());
    return ExitOk;
  }

  writeOut(QStringLiteral("x: %1  y: %2  (EPSG:%3)  radio %4 px (%5 u.m.)")
             .arg(QString::number(mapPoint.x(), 'f', 6), QString::number(mapPoint.y(), 'f', 6))
             .arg(destinationEpsg)
             .arg(radiusPixels)
             .arg(QString::number(result.tolerance, 'g', 6)));

  if (result.hits.isEmpty())
  {
    writeOut(QStringLiteral("Sin elementos a menos de %1 px (%2, %3).")
               .arg(radiusPixels)
               .arg(QString::number(mapPoint.x(), 'f', 6), QString::number(mapPoint.y(), 'f', 6)));
    return ExitOk;
  }

  for (const IdentifyHit &hit : result.hits)
  {
    writeOut(QStringLiteral("%1 — %2").arg(hit.layer->name(), hit.layer->geometryTypeName()));
    writeOut(QStringLiteral("  #%1 · %2")
               .arg(hit.fid)
               .arg(hit.inside ? QStringLiteral("dentro")
                               : QStringLiteral("a %1 px").arg(QString::number(hit.distance / unitsPerPixel, 'f', 1))));

    const QVector<VectorLayer::FieldInfo> &infos = hit.layer->fields();
    for (int i = 0; i < infos.size() && i < hit.values.size(); ++i)
      writeOut(QStringLiteral("  %1: %2").arg(infos.at(i).name, hit.values.at(i)));
  }

  return ExitOk;
}

/**
 * Contrato de Identificar sin ventana (--check-identify). Las comprobaciones de
 * geometria llaman al motor con un punto calculado; las de interaccion envian
 * eventos de raton al lienzo y leen el panel.
 */
int checkIdentify(const QStringList &layerPaths, bool asJson)
{
  if (layerPaths.isEmpty())
  {
    writeErr(QStringLiteral("Se necesitan las capas de ejemplo:"));
    writeErr(QStringLiteral("  minigis --check-identify "
                            "-l data/sample/shapefiles/parcels.shp "
                            "-l data/sample/shapefiles/cities.shp "
                            "-l data/sample/rasters/ortho_rgb.tif"));
    return ExitUsage;
  }

  bool ok = true;
  const auto check = [&ok](const QString &name, bool passed, const QString &detail) {
    writeOut(QStringLiteral("%1 %2%3")
               .arg(passed ? QStringLiteral("OK  ") : QStringLiteral("FALLO"))
               .arg(name, detail.isEmpty() ? QString() : QStringLiteral(" — ") + detail));
    if (!passed)
      ok = false;
  };

  MainWindow window(nullptr, false);
  window.resize(1000, 700);
  window.show();
  QApplication::processEvents();
  window.canvas()->setDestinationEpsg(4326);
  window.loadPaths(layerPaths);
  if (!window.waitForLoading(300000))
  {
    writeErr(QStringLiteral("La carga de capas no termino a tiempo."));
    return ExitOpenFailed;
  }

  // El layout de la ventana fija el tamano del lienzo: se espera a que se
  // estabilice antes de calcular la escala de la prueba.
  QSize lastCanvasSize;
  for (int iteration = 0; iteration < 5 && window.canvas()->size() != lastCanvasSize; ++iteration)
  {
    lastCanvasSize = window.canvas()->size();
    QApplication::processEvents();
  }

  std::shared_ptr<VectorLayer> parcels;
  std::shared_ptr<VectorLayer> cities;
  std::shared_ptr<RasterLayer> ortho;
  for (const std::shared_ptr<VectorLayer> &layer : window.canvas()->layers())
  {
    if (!layer)
      continue;
    if (layer->name().compare(QStringLiteral("parcels"), Qt::CaseInsensitive) == 0)
      parcels = layer;
    else if (layer->name().compare(QStringLiteral("cities"), Qt::CaseInsensitive) == 0)
      cities = layer;
  }
  for (const std::shared_ptr<RasterLayer> &raster : window.canvas()->rasterLayers())
  {
    if (raster && raster->sourcePath().contains(QStringLiteral("ortho_rgb"), Qt::CaseInsensitive))
      ortho = raster;
  }

  if (!parcels || !cities || !ortho)
  {
    writeErr(QStringLiteral("Faltan las capas de ejemplo esperadas (parcels, cities y ortho_rgb)."));
    writeErr(QStringLiteral("Carga: -l parcels.shp -l cities.shp -l ortho_rgb.tif"));
    return ExitUsage;
  }

  // Escala fija (0,00012 u.m./px) calculada con el tamano real del lienzo: asi
  // las distancias en pixeles no dependen del tamano de la ventana.
  const double unitsPerPixel = 0.00012;
  const QSize canvasSize = window.canvas()->size();
  const double centerX = -3.72;
  const double centerY = 40.40;
  window.canvas()->setExtent(Rectangle(centerX - unitsPerPixel * canvasSize.width() / 2.0,
                                       centerY - unitsPerPixel * canvasSize.height() / 2.0,
                                       centerX + unitsPerPixel * canvasSize.width() / 2.0,
                                       centerY + unitsPerPixel * canvasSize.height() / 2.0));

  if (std::abs(window.canvas()->mapUnitsPerPixel() - unitsPerPixel) > 1e-9)
  {
    writeErr(QStringLiteral("No se pudo fijar la escala de la prueba (u.m./px = %1).")
               .arg(window.canvas()->mapUnitsPerPixel(), 0, 'g', 12));
    return ExitUsage;
  }

  const auto runCore = [&](const std::vector<std::shared_ptr<VectorLayer>> &layers,
                           const std::shared_ptr<VectorLayer> &priority, const QPointF &point,
                           double tolerancePx, int maximumTotal = 0) {
    IdentifyRequest request;
    request.mapPoint = point;
    request.destinationEpsg = 4326;
    request.layers = layers;
    request.priorityLayer = priority;
    request.options.tolerance = tolerancePx * unitsPerPixel;
    if (maximumTotal > 0)
      request.options.maximumTotal = maximumTotal;
    return identifyAtPoint(request);
  };

  const auto single = [&](const std::shared_ptr<VectorLayer> &layer, const QPointF &point,
                          double tolerancePx) {
    return runCore({layer}, nullptr, point, tolerancePx);
  };

  const auto distancePx = [&](const IdentifyResult &result, int hitIndex) {
    return hitIndex >= 0 && hitIndex < result.hits.size() ? result.hits.at(hitIndex).distance / unitsPerPixel
                                                          : -1.0;
  };

  // 1) Punto.
  {
    const IdentifyResult result = single(cities, QPointF(-3.70379, 40.41678), 6.0);
    const bool passed = result.hits.size() == 1 && result.hits.at(0).layer == cities
                        && result.hits.at(0).fid == 0 && result.hits.at(0).inside
                        && identifyFieldValue(result, 0, QStringLiteral("name")) == QStringLiteral("Madrid");
    check(QStringLiteral("clic en un punto identifica la ciudad"), passed,
          QStringLiteral("%1 resultado(s)").arg(result.hits.size()));
  }

  // 2) Dentro de un poligono.
  {
    const IdentifyResult result = single(parcels, QPointF(-3.71, 40.41), 6.0);
    const bool passed = result.hits.size() == 1 && result.hits.at(0).inside
                        && identifyFieldValue(result, 0, QStringLiteral("parcel_id")) == QStringLiteral("P-001");
    check(QStringLiteral("clic dentro de un poligono identifica la parcela"), passed,
          QStringLiteral("%1 resultado(s)").arg(result.hits.size()));
  }

  // 3) Hueco de P-005.
  {
    const IdentifyResult result = single(parcels, QPointF(-3.74, 40.38), 6.0);
    check(QStringLiteral("el hueco del poligono no se identifica"), result.hits.isEmpty(),
          QStringLiteral("%1 resultado(s)").arg(result.hits.size()));
  }

  // 4) Parte solida del poligono con hueco.
  {
    const IdentifyResult result = single(parcels, QPointF(-3.755, 40.375), 6.0);
    const bool passed = result.hits.size() == 1 && result.hits.at(0).inside
                        && identifyFieldValue(result, 0, QStringLiteral("parcel_id")) == QStringLiteral("P-005");
    check(QStringLiteral("la parte solida de un poligono con hueco si se identifica"), passed,
          QStringLiteral("%1 resultado(s)").arg(result.hits.size()));
  }

  // 5) Cerca del borde (4,2 px) con radio de 6.
  {
    const IdentifyResult result = single(parcels, QPointF(-3.7205, 40.41), 6.0);
    const double px = distancePx(result, 0);
    const bool passed = result.hits.size() == 1 && !result.hits.at(0).inside && px >= 3.5 && px <= 5.0;
    check(QStringLiteral("un clic a 4 px del borde identifica el poligono como cercano"), passed,
          QStringLiteral("%1 resultado(s), %2 px").arg(result.hits.size()).arg(px, 0, 'f', 2));
  }

  // 6) Fuera del radio (29 px).
  {
    const IdentifyResult result = single(parcels, QPointF(-3.7235, 40.41), 6.0);
    check(QStringLiteral("a 29 px no se identifica nada"), result.hits.isEmpty(),
          QStringLiteral("%1 resultado(s)").arg(result.hits.size()));
  }

  // 7) El radio se respeta.
  {
    const IdentifyResult narrow = single(parcels, QPointF(-3.7205, 40.41), 3.0);
    const IdentifyResult wide = single(parcels, QPointF(-3.7205, 40.41), 6.0);
    check(QStringLiteral("el radio es el que se pide: 3 px no alcanza, 6 px si"),
          narrow.hits.isEmpty() && wide.hits.size() == 1,
          QStringLiteral("3 px: %1, 6 px: %2").arg(narrow.hits.size()).arg(wide.hits.size()));
  }

  // 8) Capa sin almacen: camino OGR.
  {
    Error openError;
    const std::shared_ptr<VectorLayer> bare = VectorLayer::open(parcels->sourcePath(), &openError);
    if (!bare)
    {
      check(QStringLiteral("una capa sin indice se identifica por el camino OGR"), false, openError.toText());
    }
    else
    {
      const IdentifyResult result = single(bare, QPointF(-3.71, 40.41), 6.0);
      const bool passed = result.hits.size() == 1
                          && identifyFieldValue(result, 0, QStringLiteral("parcel_id")) == QStringLiteral("P-001");
      check(QStringLiteral("una capa sin indice se identifica por el camino OGR"), passed,
            QStringLiteral("%1 resultado(s), %2 leidos").arg(result.hits.size()).arg(result.stats.featuresRead));
    }
  }

  // 9) Modo envolventes: solo se lee la geometria del candidato.
  {
    Error openError;
    const std::shared_ptr<VectorLayer> envelopeLayer = VectorLayer::open(parcels->sourcePath(), &openError);
    QString storeError;
    std::shared_ptr<GeometryStore> envelopeStore;
    if (envelopeLayer)
    {
      envelopeStore = GeometryStore::buildEnvelopeIndex(*envelopeLayer, 4326, GeometryStore::Options(), {},
                                                        &storeError);
    }

    if (!envelopeLayer || !envelopeStore)
    {
      check(QStringLiteral("una capa indexada por envolventes lee solo la geometria del candidato"), false,
            envelopeLayer ? storeError : openError.toText());
    }
    else
    {
      envelopeLayer->setGeometryStore(envelopeStore);
      const qint64 readBefore = envelopeStore->stats().geometriesRead;
      const IdentifyResult result = single(envelopeLayer, QPointF(-3.71, 40.41), 6.0);
      const qint64 read = envelopeStore->stats().geometriesRead - readBefore;
      const bool passed = result.hits.size() == 1 && read == 1
                          && identifyFieldValue(result, 0, QStringLiteral("parcel_id")) == QStringLiteral("P-001");
      check(QStringLiteral("una capa indexada por envolventes lee solo la geometria del candidato"), passed,
            QStringLiteral("features_read = %1").arg(read));
    }
  }

  // 10) Recorte de resultados.
  {
    const IdentifyResult result = runCore({parcels, cities}, nullptr, QPointF(-3.70379, 40.41678), 6.0, 1);
    check(QStringLiteral("el recorte de resultados se declara"),
          result.hits.size() == 1 && result.truncated,
          QStringLiteral("%1 resultado(s), truncated = %2")
            .arg(result.hits.size())
            .arg(result.truncated ? QStringLiteral("true") : QStringLiteral("false")));
  }

  // 11) La capa prioritaria va primero.
  {
    const IdentifyResult result = runCore({parcels, cities}, parcels, QPointF(-3.70379, 40.41678), 6.0);
    const bool passed = result.hits.size() >= 2 && result.hits.at(0).layer == parcels
                        && result.hits.at(1).layer == cities;
    check(QStringLiteral("la capa prioritaria va primero"), passed,
          QStringLiteral("%1 resultado(s)").arg(result.hits.size()));
  }

  // 12) Rapidez sobre los datos de ejemplo.
  {
    const IdentifyResult result = single(parcels, QPointF(-3.71, 40.41), 6.0);
    check(QStringLiteral("la consulta es rapida"), result.stats.elapsedMs <= 50,
          QStringLiteral("%1 ms").arg(result.stats.elapsedMs));
  }

  // --- Interaccion: clics reales sobre el lienzo y panel --------------------
  MapCanvas *canvas = window.canvas();

  const auto clickAtMap = [&](const QPointF &point) -> QPoint {
    // La transformacion se recalcula en cada clic: mostrar el dock o
    // reconstruir el panel de capas puede cambiar el tamano del lienzo y, con
    // el, la extension (el centro y la escala se conservan).
    const MapToPixel current(canvas->extent(), canvas->size());
    const QPointF pixelF = current.transform(point);
    const QPoint pixel(qRound(pixelF.x()), qRound(pixelF.y()));
    const QPointF local(pixel);
    const QPointF global = canvas->mapToGlobal(pixel);

    QMouseEvent press(QEvent::MouseButtonPress, local, global, Qt::LeftButton, Qt::LeftButton,
                      Qt::NoModifier);
    QCoreApplication::sendEvent(canvas, &press);

    QMouseEvent release(QEvent::MouseButtonRelease, local, global, Qt::LeftButton, Qt::NoButton,
                        Qt::NoModifier);
    QCoreApplication::sendEvent(canvas, &release);
    QApplication::processEvents();
    return pixel;
  };

  const auto featureRowCount = [](const std::vector<IdentifyPanel::Row> &rows) {
    int count = 0;
    for (const IdentifyPanel::Row &row : rows)
      if (row.kind == IdentifyPanel::RowKind::Feature)
        ++count;
    return count;
  };

  const auto firstFeatureLayer = [](const std::vector<IdentifyPanel::Row> &rows) {
    QString current;
    for (const IdentifyPanel::Row &row : rows)
    {
      if (row.kind == IdentifyPanel::RowKind::Layer)
        current = row.label;
      else if (row.kind == IdentifyPanel::RowKind::Feature)
        return current;
    }
    return QString();
  };

  const auto rowsContain = [](const std::vector<IdentifyPanel::Row> &rows, const QString &text) {
    for (const IdentifyPanel::Row &row : rows)
    {
      if (row.label.contains(text, Qt::CaseInsensitive)
          || row.value.contains(text, Qt::CaseInsensitive))
        return true;
    }
    return false;
  };

  const auto rowsHaveNote = [](const std::vector<IdentifyPanel::Row> &rows, const QString &text) {
    for (const IdentifyPanel::Row &row : rows)
    {
      if (row.kind == IdentifyPanel::RowKind::Note
          && row.label.contains(text, Qt::CaseInsensitive))
        return true;
    }
    return false;
  };

  // 13) Clic sin arrastre: abre el panel y muestra el elemento.
  window.selectLayer(QString());
  window.setSearchAllLayers(false);
  clickAtMap(QPointF(-3.70379, 40.41678));
  std::vector<IdentifyPanel::Row> rows = window.identifyRows();
  check(QStringLiteral("un clic sin arrastre abre el panel y muestra el elemento"),
        window.identifyPanelVisible() && rowsContain(rows, QStringLiteral("Madrid"))
          && rowsContain(rows, QStringLiteral("#0")),
        QStringLiteral("%1 fila(s)").arg(rows.size()));

  // 14) Sin seleccion: todas las capas visibles, de arriba abajo.
  window.selectLayer(QString());
  clickAtMap(QPointF(-3.70379, 40.41678));
  rows = window.identifyRows();
  check(QStringLiteral("sin seleccion se consultan todas las capas visibles, de arriba abajo"),
        featureRowCount(rows) == 2
          && firstFeatureLayer(rows).contains(QStringLiteral("cities"), Qt::CaseInsensitive),
        QStringLiteral("%1 elemento(s), primera capa: %2")
          .arg(featureRowCount(rows))
          .arg(firstFeatureLayer(rows)));

  // 15) La capa seleccionada limita la consulta.
  const bool parcelsSelected = window.selectLayer(QStringLiteral("parcels"));
  clickAtMap(QPointF(-3.70379, 40.41678));
  rows = window.identifyRows();
  check(QStringLiteral("la capa seleccionada manda"),
        parcelsSelected && featureRowCount(rows) == 1 && rowsContain(rows, QStringLiteral("P-001"))
          && !rowsContain(rows, QStringLiteral("Madrid")),
        QStringLiteral("%1 elemento(s)").arg(featureRowCount(rows)));

  // 16) Con "buscar en todas", la seleccionada va primero.
  window.selectLayer(QStringLiteral("parcels"));
  window.setSearchAllLayers(true);
  clickAtMap(QPointF(-3.70379, 40.41678));
  rows = window.identifyRows();
  check(QStringLiteral("la capa seleccionada va primero si se buscan todas"),
        featureRowCount(rows) == 2
          && firstFeatureLayer(rows).contains(QStringLiteral("parcels"), Qt::CaseInsensitive),
        QStringLiteral("%1 elemento(s), primera capa: %2")
          .arg(featureRowCount(rows))
          .arg(firstFeatureLayer(rows)));
  window.setSearchAllLayers(false);

  // 17) Una capa oculta no se identifica y se avisa.
  window.selectLayer(QStringLiteral("parcels"));
  parcels->setVisible(false);
  clickAtMap(QPointF(-3.70379, 40.41678));
  rows = window.identifyRows();
  const bool hiddenSelected = featureRowCount(rows) == 0
                              && rowsHaveNote(rows, QStringLiteral("oculta"));

  // Con la capa aun oculta y sin seleccion, no debe aparecer en los resultados.
  window.selectLayer(QString());
  clickAtMap(QPointF(-3.70379, 40.41678));
  rows = window.identifyRows();
  const bool hiddenExcluded = featureRowCount(rows) == 1
                              && rowsContain(rows, QStringLiteral("Madrid"))
                              && !rowsContain(rows, QStringLiteral("P-001"));
  parcels->setVisible(true);
  check(QStringLiteral("una capa oculta no se identifica y se avisa"), hiddenSelected && hiddenExcluded,
        QStringLiteral("seleccionada oculta: %1, sin seleccion: %2")
          .arg(hiddenSelected ? QStringLiteral("si") : QStringLiteral("no"),
               hiddenExcluded ? QStringLiteral("si") : QStringLiteral("no")));

  // 18) Un raster seleccionado no limita la busqueda.
  window.setSearchAllLayers(false);
  window.selectLayer(QString());
  const bool rasterSelected = window.selectLayer(ortho->name());
  clickAtMap(QPointF(-3.71, 40.41));
  rows = window.identifyRows();
  check(QStringLiteral("una capa raster seleccionada no limita la busqueda"),
        rasterSelected && featureRowCount(rows) >= 1 && rowsContain(rows, QStringLiteral("P-001"))
          && rowsHaveNote(rows, QStringLiteral("ráster")),
        QStringLiteral("%1 elemento(s)").arg(featureRowCount(rows)));
  window.selectLayer(QString());

  // 19) El panel agrupa por capa y muestra los campos.
  window.selectLayer(QString());
  clickAtMap(QPointF(-3.70379, 40.41678));
  rows = window.identifyRows();
  {
    QString nameValue;
    int nameDepth = -1;
    for (const IdentifyPanel::Row &row : rows)
    {
      if (row.kind == IdentifyPanel::RowKind::Field
          && row.label.compare(QStringLiteral("name"), Qt::CaseInsensitive) == 0)
      {
        nameValue = row.value;
        nameDepth = row.depth;
      }
    }

    const bool grouped = !rows.empty() && rows.front().kind == IdentifyPanel::RowKind::Layer
                         && rows.front().depth == 0;
    check(QStringLiteral("el panel agrupa por capa y muestra los campos"),
          grouped && nameValue == QStringLiteral("Madrid") && nameDepth == 2,
          QStringLiteral("name = %1, profundidad = %2").arg(nameValue).arg(nameDepth));
  }

  // 20) Marcador en el pixel pulsado. Se oculta la capa de puntos: sus cuadros
  // dependen del encuadre exacto (muestreo) y no se pueden reutilizar, que es
  // justo lo que comprueba la 21.
  window.selectLayer(QStringLiteral("parcels"));
  cities->setVisible(false);
  const QPoint markerPixel = clickAtMap(QPointF(-3.71, 40.41));
  const QImage marked = canvas->renderToImage(canvas->size(), false);
  const QColor markerColor(255, 0, 255);
  const bool markerCentered = marked.pixelColor(markerPixel) == markerColor;
  const bool markerBounded = marked.pixelColor(markerPixel.x() + 8, markerPixel.y()) != markerColor;
  check(QStringLiteral("el marcador del clic se dibuja en el pixel pulsado"),
        markerCentered && markerBounded,
        QStringLiteral("pixel (%1,%2)").arg(markerPixel.x()).arg(markerPixel.y()));

  // 21) Identificar no invalida el cuadro cacheado: el repintado reutiliza el
  // cuadro anterior en lugar de redibujar la geometria.
  const QImage reused = canvas->renderToImage(canvas->size(), false);
  Q_UNUSED(reused)
  check(QStringLiteral("identificar no invalida el cuadro cacheado"),
        canvas->lastFrameReused(),
        QStringLiteral("reutilizado: %1").arg(canvas->lastFrameReused() ? QStringLiteral("si")
                                                                       : QStringLiteral("no")));
  cities->setVisible(true);

  // 22) Arrastrar no identifica: sigue siendo paneo.
  {
    const qint64 rowsBefore = static_cast<qint64>(window.identifyRows().size());
    const Rectangle extentBefore = canvas->extent();
    const MapToPixel current(canvas->extent(), canvas->size());
    const QPointF startF = current.transform(QPointF(-3.71, 40.41));
    const QPoint start(qRound(startF.x()), qRound(startF.y()));
    const QPoint end = start + QPoint(20, 0);
    const QPointF startLocal(start);
    const QPointF endLocal(end);

    QMouseEvent press(QEvent::MouseButtonPress, startLocal, canvas->mapToGlobal(start), Qt::LeftButton,
                      Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(canvas, &press);

    QMouseEvent move(QEvent::MouseMove, endLocal, canvas->mapToGlobal(end), Qt::NoButton,
                     Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(canvas, &move);

    QMouseEvent release(QEvent::MouseButtonRelease, endLocal, canvas->mapToGlobal(end), Qt::LeftButton,
                        Qt::NoButton, Qt::NoModifier);
    QCoreApplication::sendEvent(canvas, &release);
    QApplication::processEvents();

    check(QStringLiteral("arrastrar no identifica: sigue siendo paneo"),
          static_cast<qint64>(window.identifyRows().size()) == rowsBefore && canvas->extent() != extentBefore,
          QStringLiteral("%1 fila(s)").arg(window.identifyRows().size()));
  }

  // 23) El panel avisa del recorte de resultados.
  {
    IdentifyPanel panel;
    IdentifyPanel::View view;
    view.result.mapPoint = QPointF(-3.71, 40.41);
    view.result.destinationEpsg = 4326;
    view.result.tolerance = 6.0 * unitsPerPixel;

    IdentifyHit hit;
    hit.layer = parcels;
    hit.fid = 0;
    hit.inside = true;
    hit.values = parcels->fieldValues(0);
    view.result.hits.append(hit);
    view.result.truncated = true;

    view.radiusPixels = 6;
    view.priorityLayer = parcels;
    panel.setResult(view);

    bool truncatedNote = false;
    for (const IdentifyPanel::Row &row : panel.rows())
    {
      if (row.kind == IdentifyPanel::RowKind::Note && row.label.contains(QStringLiteral("hay mas")))
        truncatedNote = true;
    }

    check(QStringLiteral("el panel avisa del recorte de resultados"), truncatedNote, QString());
  }

  // --- Seleccion y resalte ------------------------------------------------
  const QColor highlightColor(255, 212, 0);
  const auto hasHighlightNear = [&](const QImage &image, const QPoint &center) {
    for (int dy = -1; dy <= 1; ++dy)
    {
      for (int dx = -1; dx <= 1; ++dx)
      {
        const QPoint point = center + QPoint(dx, dy);
        if (image.rect().contains(point) && image.pixelColor(point) == highlightColor)
          return true;
      }
    }
    return false;
  };

  // 24) Identificar selecciona el primer resultado.
  {
    window.selectLayer(QStringLiteral("parcels"));
    clickAtMap(QPointF(-3.71, 40.41));
    check(QStringLiteral("identificar selecciona el primer resultado"),
          window.hasSelectedFeature() && window.selectedFeatureId() == 0
            && window.selectedLayerName().compare(QStringLiteral("parcels"), Qt::CaseInsensitive) == 0,
          QStringLiteral("%1 #%2").arg(window.selectedLayerName()).arg(window.selectedFeatureId()));
  }

  // 25) Resalte del elemento seleccionado.
  {
    window.selectLayer(QStringLiteral("parcels"));
    canvas->clearSelectedFeature();
    const QImage before = canvas->renderToImage(canvas->size(), false);

    const MapToPixel current(canvas->extent(), canvas->size());
    const QPointF edge = current.transform(QPointF(-3.71, 40.42));
    const QPoint edgePixel(qRound(edge.x()), qRound(edge.y()));

    canvas->setSelectedFeature(parcels, 0);
    const QImage after = canvas->renderToImage(canvas->size(), false);

    check(QStringLiteral("el objeto seleccionado se resalta en el mapa"),
          !hasHighlightNear(before, edgePixel) && hasHighlightNear(after, edgePixel),
          QStringLiteral("pixel del borde (%1,%2)").arg(edgePixel.x()).arg(edgePixel.y()));
  }

  // 26) Un clic sin resultados limpia la seleccion.
  {
    window.selectLayer(QStringLiteral("parcels"));
    clickAtMap(QPointF(-3.74, 40.38)); // hueco de P-005
    const QImage image = canvas->renderToImage(canvas->size(), false);

    const MapToPixel current(canvas->extent(), canvas->size());
    const QPointF edge = current.transform(QPointF(-3.71, 40.42));
    const QPoint edgePixel(qRound(edge.x()), qRound(edge.y()));

    check(QStringLiteral("un clic sin resultados limpia la seleccion"),
          !window.hasSelectedFeature() && !hasHighlightNear(image, edgePixel),
          QStringLiteral("seleccion: %1").arg(window.hasSelectedFeature() ? QStringLiteral("si")
                                                                         : QStringLiteral("no")));
  }

  // 27) La tabla se mueve al registro seleccionado.
  {
    window.selectLayer(QStringLiteral("parcels"));
    window.showAttributeTable(true);
    clickAtMap(QPointF(-3.71, 40.39)); // P-003, fid 2
    check(QStringLiteral("la tabla se mueve al registro seleccionado"),
          window.attributeTableLayerName().compare(QStringLiteral("parcels"), Qt::CaseInsensitive) == 0
            && window.attributeTableCurrentRow() == 2 && window.selectedFeatureId() == 2,
          QStringLiteral("%1, fila %2")
            .arg(window.attributeTableLayerName())
            .arg(window.attributeTableCurrentRow()));
  }

  // 28) La tabla cambia a la capa del objeto.
  {
    window.selectLayer(QString()); // sin seleccion en el arbol: Madrid gana por apilado
    clickAtMap(QPointF(-3.70379, 40.41678)); // Madrid, cities fid 0
    check(QStringLiteral("la tabla cambia a la capa del objeto"),
          window.attributeTableLayerName().compare(QStringLiteral("cities"), Qt::CaseInsensitive) == 0
            && window.attributeTableCurrentRow() == 0 && window.selectedFeatureId() == 0,
          QStringLiteral("%1, fila %2")
            .arg(window.attributeTableLayerName())
            .arg(window.attributeTableCurrentRow()));
  }

  // 29) La tabla oculta no se mueve.
  {
    window.showAttributeTable(false);
    const bool parcelsSelected = window.selectLayer(QStringLiteral("parcels"));
    const int rowBefore = window.attributeTableCurrentRow();
    clickAtMap(QPointF(-3.71, 40.41)); // P-001; si la tabla estuviera visible, iria a la fila 0

    check(QStringLiteral("la tabla oculta no se mueve"),
          parcelsSelected
            && window.attributeTableLayerName().compare(QStringLiteral("parcels"), Qt::CaseInsensitive) == 0
            && window.attributeTableCurrentRow() == rowBefore,
          QStringLiteral("%1, fila %2 (antes %3)")
            .arg(window.attributeTableLayerName())
            .arg(window.attributeTableCurrentRow())
            .arg(rowBefore));
  }

  // 30) La seleccion no invalida el cuadro cacheado.
  {
    cities->setVisible(false);
    clickAtMap(QPointF(-3.71, 40.41)); // selecciona P-001
    canvas->renderToImage(canvas->size(), false);
    canvas->renderToImage(canvas->size(), false);
    check(QStringLiteral("la seleccion no invalida el cuadro cacheado"),
          canvas->lastFrameReused(),
          QStringLiteral("reutilizado: %1").arg(canvas->lastFrameReused() ? QStringLiteral("si")
                                                                         : QStringLiteral("no")));
    cities->setVisible(true);
  }

  // 31) El panel marca el elemento seleccionado.
  {
    bool marked = false;
    for (const IdentifyPanel::Row &row : window.identifyRows())
    {
      if (row.kind == IdentifyPanel::RowKind::Feature
          && row.label.contains(QStringLiteral("(seleccionado)")))
        marked = true;
    }
    check(QStringLiteral("el panel marca el elemento seleccionado"), marked, QString());
  }

  if (asJson)
  {
    QJsonObject root;
    root.insert(QStringLiteral("ok"), ok);
    writeOut(QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented)).trimmed());
  }

  return ok ? ExitOk : ExitUsage;
}

/**
 * Contrato de un proyecto QGIS (`--check-project`): abre el fixture, comprueba
 * lo que muestra, cambia visibilidad, simbologia, etiquetas, raster y extension,
 * guarda y vuelve a leer el archivo para verificar que los cambios persisten y
 * que las capas anadidas/cerradas se reflejan sin perder lo desconocido.
 */
int checkProject(const QString &projectPath, bool asJson)
{
  if (projectPath.isEmpty())
  {
    writeErr(QStringLiteral("Se necesita un proyecto: minigis --check-project <proyecto.qgz>"));
    return ExitUsage;
  }
  if (!QFileInfo::exists(projectPath))
  {
    writeErr(QStringLiteral("No existe el proyecto: %1").arg(QDir::toNativeSeparators(projectPath)));
    return ExitFileNotFound;
  }

  bool ok = true;
  const auto check = [&ok](const QString &name, bool passed, const QString &detail = QString()) {
    writeOut(QStringLiteral("%1 %2%3")
               .arg(passed ? QStringLiteral("OK  ") : QStringLiteral("FALLO"))
               .arg(name, detail.isEmpty() ? QString() : QStringLiteral(" — ") + detail));
    if (!passed)
      ok = false;
  };

  Error error;
  std::unique_ptr<QgisProject> seed;
  if (!QgisProject::load(projectPath, &seed, &error))
  {
    writeErr(error.toText());
    return ExitProjectFailed;
  }

  QTemporaryDir temporary;
  if (!temporary.isValid())
  {
    writeErr(QStringLiteral("No se pudo crear una carpeta temporal para la prueba."));
    return ExitProjectFailed;
  }

  const QString workingPath = temporary.filePath(QStringLiteral("proyecto-prueba.qgz"));
  if (!seed->save(workingPath, &error))
  {
    writeErr(error.toText());
    return ExitProjectFailed;
  }

  MainWindow window(nullptr, false);
  window.resize(1200, 800);
  if (!window.openProject(workingPath))
  {
    writeErr(QStringLiteral("MainWindow no pudo abrir el proyecto de prueba."));
    return ExitProjectFailed;
  }
  if (!window.waitForLoading(300000))
  {
    writeErr(QStringLiteral("La carga del proyecto no termino a tiempo."));
    return ExitProjectFailed;
  }

  check(QStringLiteral("se abre el proyecto en la ventana"), window.hasProject()
          && window.projectPath() == workingPath, window.projectPath());
  check(QStringLiteral("capas abribles del proyecto"), window.projectLayerCount() == 4,
        QStringLiteral("%1 capas").arg(window.projectLayerCount()));
  check(QStringLiteral("capas en el lienzo"), window.canvas()->layers().size() == 3
          && window.canvas()->rasterLayers().size() == 1,
        QStringLiteral("%1 vectoriales, %2 raster").arg(window.canvas()->layers().size())
          .arg(window.canvas()->rasterLayers().size()));

  const auto vectorByName = [&window](const QString &name) -> std::shared_ptr<VectorLayer> {
    for (const std::shared_ptr<VectorLayer> &layer : window.canvas()->layers())
    {
      if (layer && layer->name() == name)
        return layer;
    }
    return {};
  };

  QStringList vectorNames;
  for (const std::shared_ptr<VectorLayer> &layer : window.canvas()->layers())
    vectorNames << layer->name();
  check(QStringLiteral("orden y nombres del proyecto"),
        vectorNames == QStringList {QStringLiteral("parcels"), QStringLiteral("parcels_categorizado"),
                                    QStringLiteral("cities")},
        vectorNames.join(QStringLiteral(", ")));

  check(QStringLiteral("SRC del lienzo"), window.canvas()->destinationEpsg() == 25830,
        crsLabel(window.canvas()->destinationEpsg()));

  const Rectangle expectedExtent = seed->extent();
  const Rectangle view = window.canvas()->extent();
  check(QStringLiteral("encuadre del proyecto"),
        std::abs(view.xMin() - expectedExtent.xMin()) < 1e-6
          && std::abs(view.yMin() - expectedExtent.yMin()) < 1e-6
          && std::abs(view.xMax() - expectedExtent.xMax()) < 1e-6
          && std::abs(view.yMax() - expectedExtent.yMax()) < 1e-6,
        view.toString());

  const std::shared_ptr<VectorLayer> parcels = vectorByName(QStringLiteral("parcels"));
  const std::shared_ptr<VectorLayer> categorized = vectorByName(QStringLiteral("parcels_categorizado"));
  const std::shared_ptr<VectorLayer> cities = vectorByName(QStringLiteral("cities"));
  const std::shared_ptr<RasterLayer> raster = window.canvas()->rasterLayers().empty()
                                                ? nullptr
                                                : window.canvas()->rasterLayers().front();

  check(QStringLiteral("visibilidad del proyecto"), categorized && !categorized->isVisible(),
        categorized ? QString() : QStringLiteral("falta parcels_categorizado"));
  check(QStringLiteral("simbologia de parcels"),
        parcels && parcels->style().fillColor == QColor(200, 80, 40)
          && std::abs(parcels->style().strokeWidth - 1.8898) < 0.01,
        parcels ? parcels->style().fillColor.name(QColor::HexRgb) : QString());
  check(QStringLiteral("simbologia de cities"),
        cities && std::abs(cities->style().pointSize - 9.4488) < 0.01,
        cities ? QString::number(cities->style().pointSize, 'f', 4) : QString());
  check(QStringLiteral("etiquetas de cities"),
        cities && cities->labelStyle().enabled && cities->labelStyle().fields == QStringList {QStringLiteral("name")}
          && std::abs(cities->labelStyle().minimumScale - 66.1458) < 1.0,
        cities ? cities->labelStyle().fields.join(QLatin1Char(',')) : QString());
  check(QStringLiteral("estilo del raster"),
        raster && raster->style().opacity == 80 && raster->style().redBand == 1
          && raster->style().greenBand == 2 && raster->style().blueBand == 3,
        raster ? QStringLiteral("opacidad %1").arg(raster->style().opacity) : QString());
  check(QStringLiteral("capa no disponible informada"), !window.unavailableProjectLayers().isEmpty(),
        window.unavailableProjectLayers().join(QStringLiteral("; ")));
  check(QStringLiteral("el proyecto recien abierto esta limpio"), !window.isProjectModified());

  // Volver al estado guardado tiene que dejar el proyecto limpio otra vez.
  if (parcels)
  {
    parcels->setVisible(false);
    const bool dirtyAfterHide = window.isProjectModified();
    parcels->setVisible(true);
    check(QStringLiteral("volver al estado guardado deja el proyecto limpio"),
          dirtyAfterHide && !window.isProjectModified());
  }

  // Cambios equivalentes a los que hace el usuario en los dialogos y el panel.
  if (parcels && cities && raster)
  {
    Style style = parcels->style();
    style.fillColor = QColor(10, 20, 30);
    style.strokeWidth = 2.0;
    parcels->setStyle(style);
    parcels->setVisible(false);

    LabelStyle labels = cities->labelStyle();
    labels.fields = QStringList {QStringLiteral("name"), QStringLiteral("country")};
    labels.fontSize = 12.0;
    labels.haloEnabled = false;
    cities->setLabelStyle(labels);

    RasterStyle rasterStyle = raster->style();
    rasterStyle.opacity = 50;
    raster->setStyle(rasterStyle);

    Rectangle smaller = view;
    smaller = Rectangle(view.centerX() - view.width() / 4.0, view.centerY() - view.height() / 4.0,
                        view.centerX() + view.width() / 4.0, view.centerY() + view.height() / 4.0);
    window.canvas()->setExtent(smaller);
  }

  check(QStringLiteral("el proyecto queda modificado"), window.isProjectModified());
  check(QStringLiteral("el titulo marca los cambios"), window.windowTitle().contains(QLatin1Char('*')),
        window.windowTitle());

  QMetaObject::invokeMethod(&window, "saveProject", Qt::DirectConnection);
  check(QStringLiteral("guardar deja el proyecto limpio"), !window.isProjectModified());
  check(QStringLiteral("se creo la copia del proyecto al guardar"),
        QFileInfo::exists(workingPath + QStringLiteral(".bak")));

  std::unique_ptr<QgisProject> saved;
  if (!QgisProject::load(workingPath, &saved, &error))
  {
    check(QStringLiteral("el proyecto guardado se puede releer"), false, error.toText());
    return ok ? ExitOk : ExitUsage;
  }

  bool parcelsSaved = false;
  bool labelsSaved = false;
  bool rasterSaved = false;
  for (const ProjectLayer &layer : saved->layers())
  {
    if (layer.name == QStringLiteral("parcels"))
    {
      parcelsSaved = !layer.visible && layer.style.fillColor == QColor(10, 20, 30)
                     && std::abs(layer.style.strokeWidth - 2.0) < 1e-9;
    }
    else if (layer.name == QStringLiteral("cities"))
    {
      labelsSaved = layer.labels.enabled && layer.labels.fields.size() == 2
                    && std::abs(layer.labels.fontSize - 12.0) < 1e-9 && !layer.labels.haloEnabled;
    }
    else if (layer.name == QStringLiteral("orto"))
    {
      rasterSaved = layer.raster.opacity == 50;
    }
  }
  check(QStringLiteral("se guardan visibilidad y estilo"), parcelsSaved);
  check(QStringLiteral("se guardan las etiquetas"), labelsSaved);
  check(QStringLiteral("se guarda el estilo del raster"), rasterSaved);
  check(QStringLiteral("se guarda el encuadre"),
        saved->hasExtent() && std::abs(saved->extent().width() - view.width() / 2.0) < 1e-6,
        saved->hasExtent() ? saved->extent().toString() : QStringLiteral("sin extension"));
  check(QStringLiteral("se conserva el nodo desconocido"),
        saved->document().child(QStringLiteral("minigisPrueba")) != nullptr);

  // Anadir una capa de la sesion y cerrar otra: ambas cosas deben persistir.
  const QString extraLayer = QDir(QStringLiteral(MINIGIS_SAMPLE_DATA_DIR))
                               .absoluteFilePath(QStringLiteral("shapefiles/parcels_utm30.shp"));
  if (window.openLayer(extraLayer, false))
  {
    check(QStringLiteral("la capa anadida marca el proyecto"), window.isProjectModified());
    QMetaObject::invokeMethod(&window, "saveProject", Qt::DirectConnection);

    if (categorized)
      window.canvas()->removeLayer(categorized);
    check(QStringLiteral("cerrar una capa marca el proyecto"), window.isProjectModified());
    QMetaObject::invokeMethod(&window, "saveProject", Qt::DirectConnection);
  }
  else
  {
    check(QStringLiteral("se puede anadir una capa al proyecto"), false, extraLayer);
  }

  std::unique_ptr<QgisProject> finalProject;
  if (QgisProject::load(workingPath, &finalProject, &error))
  {
    bool added = false;
    bool removed = true;
    for (const ProjectLayer &layer : finalProject->layers())
    {
      if (layer.name == QStringLiteral("parcels_utm30"))
        added = true;
      if (layer.name == QStringLiteral("parcels_categorizado"))
        removed = false;
    }
    check(QStringLiteral("la capa anadida se guarda"), added);
    check(QStringLiteral("la capa cerrada se elimina"), removed);
    check(QStringLiteral("el proyecto final conserva las capas no disponibles"),
          !finalProject->unavailableLayers().isEmpty());
  }
  else
  {
    check(QStringLiteral("el proyecto final se puede releer"), false, error.toText());
  }

  if (asJson)
  {
    QJsonObject root;
    root.insert(QStringLiteral("ok"), ok);
    root.insert(QStringLiteral("project"), QDir::toNativeSeparators(workingPath));
    writeOut(QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented)).trimmed());
  }

  // La puerta de QGIS necesita el artefacto guardado; el resto de ejecuciones
  // no dejan archivos fuera de la carpeta temporal.
  const QString artifact = qEnvironmentVariable("MINIGIS_PROJECT_ARTIFACT");
  if (!artifact.isEmpty())
  {
    QDir().mkpath(QFileInfo(artifact).absolutePath());
    QFile::remove(artifact);
    if (!QFile::copy(workingPath, artifact))
      check(QStringLiteral("se copia el proyecto para la puerta de QGIS"), false, artifact);
  }

  writeOut(ok ? QStringLiteral("Proyecto: todas las comprobaciones en OK")
              : QStringLiteral("Proyecto: hay comprobaciones en FALLO"));
  return ok ? ExitOk : ExitUsage;
}

} // namespace

int main(int argc, char *argv[])
{
  // Los modos sin ventana deben fijar la plataforma de Qt antes de crear
  // QApplication:
  //   * --info, --help, --version, --list-drivers y --snapshot se ejecutan con
  //     la plataforma "offscreen" (no necesitan pantalla ni fuentes).
  //   * --snapshot-window captura la interfaz completa; para que el texto salga
  //     con las fuentes del sistema se deja la plataforma nativa.
  // Si el usuario ya definio QT_QPA_PLATFORM se respeta su eleccion.
  bool headlessRequested = false;
  bool windowCapture = false;
  for (int i = 1; i < argc; ++i)
  {
    const QString argument = QString::fromLocal8Bit(argv[i]);
    if (argument == QStringLiteral("--snapshot-window") || argument == QStringLiteral("--snapshot-about"))
    {
      headlessRequested = true;
      windowCapture = true;
    }
    else if (argument == QStringLiteral("--info") || argument == QStringLiteral("-i")
             || argument == QStringLiteral("--list-drivers")
             || argument == QStringLiteral("--dlls")
             || argument == QStringLiteral("--snapshot")
             || argument == QStringLiteral("--bench")
             || argument == QStringLiteral("--index-shp")
             || argument == QStringLiteral("--check-refresh")
             || argument == QStringLiteral("--check-grid")
             || argument == QStringLiteral("--check-raster")
             || argument == QStringLiteral("--check-mosaic")
             || argument == QStringLiteral("--snapshot-progress")
             || argument == QStringLiteral("--check-layers")
             || argument == QStringLiteral("--check-identify")
             || argument == QStringLiteral("--project-info")
             || argument == QStringLiteral("--save-project")
             || argument == QStringLiteral("--check-project")
             || argument == QStringLiteral("--check-kml")
             || argument == QStringLiteral("--check-geoparquet")
             || argument == QStringLiteral("--check-pg")
             || argument == QStringLiteral("--identify-at")
             || argument == QStringLiteral("--help") || argument == QStringLiteral("-h")
             || argument == QStringLiteral("--version") || argument == QStringLiteral("-v"))
    {
      headlessRequested = true;
    }
  }
  if (headlessRequested && !windowCapture && qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM"))
    qputenv("QT_QPA_PLATFORM", "offscreen");

#ifdef Q_OS_WIN
  // La consola de Windows no usa UTF-8 por defecto: sin esto, los acentos de los
  // mensajes salen con caracteres extranos al ejecutar desde cmd.exe.
  if (headlessRequested)
    SetConsoleOutputCP(kUtf8CodePage);
#endif

  QApplication app(argc, argv);
  QCoreApplication::setApplicationName(QStringLiteral("MiniGIS"));
  QCoreApplication::setOrganizationName(QStringLiteral("MiniGIS"));
  QCoreApplication::setApplicationVersion(QString::fromUtf8(MINIGIS_VERSION));

  QCommandLineParser parser;
  parser.setApplicationDescription(
    QStringLiteral("MiniGIS: visor de shapefiles y otras capas vectoriales (Qt 6 + GDAL)"));
  const QCommandLineOption helpOption = parser.addHelpOption();
  const QCommandLineOption versionOption = parser.addVersionOption();

  const QCommandLineOption infoOption({QStringLiteral("i"), QStringLiteral("info")},
                                      QStringLiteral("Muestra la informacion de las capas y sale"));
  const QCommandLineOption jsonOption(QStringLiteral("json"),
                                      QStringLiteral("Salida en JSON (junto a --info, --check-* o --project-info)"));
  const QCommandLineOption driversOption(QStringLiteral("list-drivers"),
                                         QStringLiteral("Lista los drivers vectoriales de GDAL y sale"));
  const QCommandLineOption dllsOption(
    QStringLiteral("dlls"),
    QStringLiteral("Lista las DLLs cargadas desde la carpeta del ejecutable y su version"));
  const QCommandLineOption snapshotAboutOption(
    QStringLiteral("snapshot-about"),
    QStringLiteral("Captura el dialogo «Acerca de» a <archivo.png> y sale"),
    QStringLiteral("archivo.png"));
  const QCommandLineOption snapshotOption(QStringLiteral("snapshot"),
                                          QStringLiteral("Renderiza el mapa a <archivo.png> sin abrir ventana"),
                                          QStringLiteral("archivo.png"));
  const QCommandLineOption snapshotWindowOption(QStringLiteral("snapshot-window"),
                                                QStringLiteral("Captura la interfaz completa a <archivo.png>"),
                                                QStringLiteral("archivo.png"));
  const QCommandLineOption layerOption({QStringLiteral("l"), QStringLiteral("layer")},
                                       QStringLiteral("Capa a cargar; se puede repetir"),
                                       QStringLiteral("archivo"));
  const QCommandLineOption layerListOption(
    QStringLiteral("layer-list"),
    QStringLiteral("Carga las rutas de <archivo.txt>, una por linea (las relativas se resuelven contra "
                   "la carpeta del archivo); necesario con cientos de capas"),
    QStringLiteral("archivo.txt"));
  const QCommandLineOption connectionsOption(
    QStringLiteral("connections"),
    QStringLiteral("Catalogo de conexiones PostGIS (Connections.xml de Mapa Digital)"),
    QStringLiteral("Connections.xml"));
  const QCommandLineOption extentOption(QStringLiteral("extent"),
                                        QStringLiteral("Extension inicial: xmin,ymin,xmax,ymax"),
                                        QStringLiteral("xmin,ymin,xmax,ymax"));
  const QCommandLineOption sizeOption(QStringLiteral("size"),
                                      QStringLiteral("Tamano de la imagen: AnchoxAlto"),
                                      QStringLiteral("AnchoxAlto"), QStringLiteral("1200x800"));
  const QCommandLineOption crsOption(QStringLiteral("crs"),
                                     QStringLiteral("SRC de destino del dibujo (EPSG:xxxx)"),
                                     QStringLiteral("EPSG:xxxx"), QStringLiteral("EPSG:4326"));
  const QCommandLineOption maxFeaturesOption(QStringLiteral("max-features"),
                                             QStringLiteral("Limite de elementos dibujados por capa (0 = sin limite)"),
                                             QStringLiteral("n"), QStringLiteral("0"));
  const QCommandLineOption verboseOption({QStringLiteral("V"), QStringLiteral("verbose")},
                                         QStringLiteral("Salida detallada en stderr"));
  const QCommandLineOption benchOption(QStringLiteral("bench"),
                                       QStringLiteral("Mide cuadros de paneo/zoom sin abrir ventana (numero de cuadros)"),
                                       QStringLiteral("cuadros"), QStringLiteral("30"));
  const QCommandLineOption benchScenarioOption(QStringLiteral("bench-scenario"),
                                               QStringLiteral("Gesto simulado en --bench: pan | zoom | mixed"),
                                               QStringLiteral("gesto"), QStringLiteral("mixed"));
  const QCommandLineOption benchBudgetOption(QStringLiteral("bench-budget"),
                                             QStringLiteral("Presupuesto de ms por cuadro (p90); si se supera, sale con codigo 6"),
                                             QStringLiteral("ms"), QStringLiteral("0"));
  const QCommandLineOption rendererOption(QStringLiteral("renderer"),
                                          QStringLiteral("Motor de dibujo: auto | legacy | fast"),
                                          QStringLiteral("motor"), QStringLiteral("auto"));
  const QCommandLineOption vertexBudgetOption(QStringLiteral("vertex-budget"),
                                              QStringLiteral("Vertices maximos por cuadro en el motor acelerado (0 = sin limite)"),
                                              QStringLiteral("n"), QStringLiteral("600000"));
  const QCommandLineOption spatialFilterOption(QStringLiteral("spatial-filter"),
                                               QStringLiteral("Filtra en origen con el indice del archivo (util en capas que no caben en memoria)"));
  const QCommandLineOption pgNoIndexOption(
    QStringLiteral("pg-no-index"),
    QStringLiteral("Con capas PostGIS: dibuja bajo demanda sin construir el almacen (tablas enormes)"));
  const QCommandLineOption labelFieldOption(QStringLiteral("label-field"),
                                            QStringLiteral("Etiqueta los elementos con estos campos (separados por comas)"),
                                            QStringLiteral("campo[,campo]"));
  const QCommandLineOption labelSizeOption(QStringLiteral("label-size"),
                                           QStringLiteral("Tamano de la fuente de las etiquetas, en puntos"),
                                           QStringLiteral("pt"), QStringLiteral("10"));
  const QCommandLineOption labelMapSizeOption(
    QStringLiteral("label-map-size"),
    QStringLiteral("Tamano de la fuente en UNIDADES DEL MAPA (el texto crece al acercarse)"),
    QStringLiteral("u.m."));
  const QCommandLineOption noLabelsOption(QStringLiteral("no-labels"),
                                          QStringLiteral("Abre las capas con las etiquetas desactivadas"));
  const QCommandLineOption snapshotDialogOption(QStringLiteral("snapshot-dialog"),
                                                QStringLiteral("Captura el dialogo de etiquetas a <archivo.png> y sale"),
                                                QStringLiteral("archivo.png"));
  const QCommandLineOption snapshotRasterDialogOption(
    QStringLiteral("snapshot-raster-dialog"),
    QStringLiteral("Captura el dialogo de estilo raster a <archivo.png> y sale"),
    QStringLiteral("archivo.png"));
  const QCommandLineOption checkLabelsOption(QStringLiteral("check-labels"),
                                             QStringLiteral("Comprueba el etiquetado (campos, escala, solapes, cache)"));
  const QCommandLineOption checkRefreshOption(QStringLiteral("check-refresh"),
                                              QStringLiteral("Comprueba que el mapa se redibuja al cambiar simbologia o visibilidad"));
  const QCommandLineOption checkGridOption(
    QStringLiteral("check-grid"),
    QStringLiteral("Comprueba la grilla del lienzo: lineas, angulo, subdivisiones, modos, opacidad y cache"));
  const QCommandLineOption checkLayersOption(
    QStringLiteral("check-layers"),
    QStringLiteral("Comprueba que un archivo con varias capas (GeoPackage) se carga, se encuadra y se "
                   "dibuja entero, y que el panel las agrupa"));
  const QCommandLineOption checkRasterOption(
    QStringLiteral("check-raster"),
    QStringLiteral("Comprueba el dibujado raster: cuadrantes, extension, reproyeccion, NoData, contraste, "
                   "paleta, redibujado, paneo y lectura acotada"));
  const QCommandLineOption checkMosaicOption(
    QStringLiteral("check-mosaic"),
    QStringLiteral("Comprueba el mosaico de varias hojas raster: registro, extension union, colocacion "
                   "de cada hoja, costuras y lectura"));
  const QCommandLineOption mosaicCacheOption(
    QStringLiteral("mosaic-cache"),
    QStringLiteral("Carpeta de cache de las replicas de mosaico (por defecto, la del usuario)"),
    QStringLiteral("dir"));
  const QCommandLineOption noMosaicReplicaOption(
    QStringLiteral("no-mosaic-replica"),
    QStringLiteral("Dibuja los mosaicos siempre desde las hojas (diagnostico y medida del respaldo)"));
  const QCommandLineOption snapshotProgressOption(
    QStringLiteral("snapshot-progress"),
    QStringLiteral("Captura la ventana de progreso de la carga de un mosaico a <archivo.png> y sale"),
    QStringLiteral("archivo.png"));
  const QCommandLineOption checkKmlOption(
    QStringLiteral("check-kml"),
    QStringLiteral("Comprueba que un KML/KMZ se lee completo: capas, elementos, tipos y estilos"));
  const QCommandLineOption checkGeoParquetOption(
    QStringLiteral("check-geoparquet"),
    QStringLiteral("Comprueba que un GeoParquet se lee completo: capas, elementos, geometria, "
                   "atributos y almacen"));
  const QCommandLineOption checkPgOption(
    QStringLiteral("check-pg"),
    QStringLiteral("Comprueba un esquema PostGIS: tablas, geometria, elementos y apertura"));
  const QCommandLineOption snapshotPgDialogOption(
    QStringLiteral("snapshot-pg-dialog"),
    QStringLiteral("Captura el dialogo de conexion PostGIS a <archivo.png> y sale"),
    QStringLiteral("archivo.png"));
  const QCommandLineOption identifyAtOption(
    QStringLiteral("identify-at"),
    QStringLiteral("Identifica el elemento bajo <x,y> (coordenadas del SRC de destino) y sale"),
    QStringLiteral("x,y"));
  const QCommandLineOption identifyRadiusOption(
    QStringLiteral("identify-radius"),
    QStringLiteral("Radio de busqueda de Identificar, en pixeles"),
    QStringLiteral("px"), QStringLiteral("6"));
  const QCommandLineOption identifyLayerOption(
    QStringLiteral("identify-layer"),
    QStringLiteral("Limita Identificar a la capa con ese nombre"),
    QStringLiteral("nombre"));
  const QCommandLineOption checkIdentifyOption(
    QStringLiteral("check-identify"),
    QStringLiteral("Comprueba Identificar: geometria, huecos, radio, alcance, orden, panel, "
                   "marcador, seleccion/resalte, tabla y cache"));
  const QCommandLineOption projectInfoOption(
    QStringLiteral("project-info"),
    QStringLiteral("Resume un proyecto de QGIS (.qgz/.qgs) y sale; con --json, salida para scripts"));
  const QCommandLineOption saveProjectOption(
    QStringLiteral("save-project"),
    QStringLiteral("Guarda una copia del proyecto en <salida.qgz|salida.qgs> y sale"),
    QStringLiteral("salida"));
  const QCommandLineOption checkProjectOption(
    QStringLiteral("check-project"),
    QStringLiteral("Comprueba el contrato de un proyecto QGIS: lectura, cambios, guardado y reapertura"));
  const QCommandLineOption withAttributesOption(QStringLiteral("with-attributes"),
                                               QStringLiteral("Con --snapshot-window: incluye la tabla de atributos en la captura"));
  const QCommandLineOption indexShpOption(QStringLiteral("index-shp"),
                                          QStringLiteral("Diagnostico: indexa las envolventes de <archivo.shp> y las verifica contra GDAL"),
                                          QStringLiteral("archivo.shp"));
  const QCommandLineOption readBudgetOption(QStringLiteral("read-budget"),
                                            QStringLiteral("Elementos leidos del archivo por cuadro en capas indexadas por envolventes (0 = sin limite)"),
                                            QStringLiteral("n"), QStringLiteral("40000"));
  const QCommandLineOption rasterStretchOption(QStringLiteral("raster-stretch"),
                                               QStringLiteral("Estiramiento de contraste de los rasters: none | minmax | percentclip (por defecto none)"),
                                               QStringLiteral("modo"));
  const QCommandLineOption rasterBandsOption(QStringLiteral("raster-bands"),
                                             QStringLiteral("Bandas del raster: R,G,B o una sola (escala de grises)"),
                                             QStringLiteral("bandas"));
  const QCommandLineOption rasterOpacityOption(QStringLiteral("raster-opacity"),
                                               QStringLiteral("Opacidad de los rasters (0-100)"),
                                               QStringLiteral("0-100"), QStringLiteral("100"));

  parser.addOptions({infoOption, jsonOption, driversOption, dllsOption, snapshotOption, snapshotWindowOption,
                     snapshotAboutOption,
                     layerOption, layerListOption, extentOption, sizeOption, crsOption, maxFeaturesOption,
                     verboseOption,
                     benchOption, benchScenarioOption, benchBudgetOption, rendererOption, vertexBudgetOption,
                     spatialFilterOption, readBudgetOption, indexShpOption, withAttributesOption,
                     pgNoIndexOption,
                     checkRefreshOption, checkLabelsOption, checkLayersOption, snapshotDialogOption,
                     checkGridOption,
                     snapshotRasterDialogOption, checkRasterOption, checkMosaicOption, labelFieldOption,
                     labelSizeOption,
                     mosaicCacheOption, noMosaicReplicaOption, snapshotProgressOption,
                     labelMapSizeOption, noLabelsOption, rasterStretchOption, rasterBandsOption,
                     rasterOpacityOption, identifyAtOption, identifyRadiusOption, identifyLayerOption,
                     checkIdentifyOption, projectInfoOption, saveProjectOption, checkProjectOption,
                     checkKmlOption, checkGeoParquetOption, checkPgOption, connectionsOption,
                     snapshotPgDialogOption});
  parser.addPositionalArgument(QStringLiteral("archivo"),
                              QStringLiteral("Capas a cargar (opcional, se puede repetir)"),
                              QStringLiteral("[archivo...]"));

  if (!parser.parse(QCoreApplication::arguments()))
  {
    writeErr(parser.errorText());
    writeErr(QString());
    writeErr(helpText(parser));
    return ExitUsage;
  }

  if (parser.isSet(helpOption))
  {
    writeOut(helpText(parser));
    return ExitOk;
  }

  if (parser.isSet(versionOption))
  {
    writeOut(versionText());
    return ExitOk;
  }

  g_verbose = parser.isSet(verboseOption);

  // El catalogo de conexiones se fija antes de abrir nada: VectorLayer lo
  // consulta al abrir cada capa pg:, y el GUI lo usara para el dialogo.
  PgConnectionCatalog::setExplicitPath(parser.value(connectionsOption).trimmed());

  const bool pgNoIndex = parser.isSet(pgNoIndexOption);

  // Opciones de Identificar. Se validan antes de inicializar GDAL: un error de
  // uso no debe abrirGDAL ni registrar drivers.
  QPointF identifyPoint;
  bool hasIdentifyPoint = false;
  if (parser.isSet(identifyAtOption))
  {
    if (!parsePoint(parser.value(identifyAtOption), &identifyPoint))
    {
      writeErr(QStringLiteral("Coordenadas no validas: «%1». Ejemplo: --identify-at -3.70379,40.41678")
                 .arg(parser.value(identifyAtOption)));
      return ExitUsage;
    }
    hasIdentifyPoint = true;
  }

  int identifyRadiusPixels = 6;
  if (parser.isSet(identifyRadiusOption))
  {
    bool ok = false;
    identifyRadiusPixels = parser.value(identifyRadiusOption).toInt(&ok);
    if (!ok || identifyRadiusPixels < 1)
    {
      writeErr(QStringLiteral("Radio no valido: «%1». Debe ser un entero >= 1 (pixeles).")
                 .arg(parser.value(identifyRadiusOption)));
      return ExitUsage;
    }
  }

  const QString identifyLayerName = parser.value(identifyLayerOption).trimmed();

  // Registro de drivers y localizacion de proj.db / GDAL_DATA. Sin esto, GDAL
  // no reconoce ningun formato y toda apertura de capa falla.
  const RuntimeInfo runtime = initializeGdal();
  logVerbose(QStringLiteral("GDAL %1, PROJ %2, PROJ_DATA %3")
               .arg(runtime.gdalVersion,
                    runtime.projVersion,
                    runtime.projDataFound ? runtime.projDataDir : QStringLiteral("no encontrado")));

  if (parser.isSet(driversOption))
  {
    const QStringList drivers = vectorDriverNames();
    logVerbose(QStringLiteral("drivers vectoriales disponibles: %1").arg(drivers.size()));
    for (const QString &name : drivers)
      writeOut(name);
    return ExitOk;
  }

  // DLLs cargadas desde la carpeta del ejecutable: es la misma lista que muestra
  // el dialogo "Acerca de" y sirve para comprobarla sin abrir la interfaz.
  if (parser.isSet(dllsOption))
  {
    const QList<RuntimeDllInfo> dlls = loadedRuntimeDlls();
    logVerbose(QStringLiteral("DLLs cargadas desde el ejecutable: %1").arg(dlls.size()));
    writeOut(runtimeDllsText());
    return ExitOk;
  }

  // Captura del dialogo "Acerca de": mismo patron que --snapshot-dialog y
  // --snapshot-raster-dialog, para revisar el diseno y para las pruebas.
  if (parser.isSet(snapshotAboutOption))
  {
    AboutDialog dialog(nullptr);
    dialog.show();
    QCoreApplication::processEvents();

    const QString dialogPath = parser.value(snapshotAboutOption);
    if (!dialog.grab().save(dialogPath))
    {
      writeErr(QStringLiteral("No se pudo escribir la imagen: %1").arg(QDir::toNativeSeparators(dialogPath)));
      return ExitRenderFailed;
    }

    writeOut(QStringLiteral("Imagen escrita: %1").arg(QDir::toNativeSeparators(dialogPath)));
    return ExitOk;
  }

  // Opciones de etiquetado (se aplican a cada capa que se abra en los modos sin
  // ventana y tambien a la interfaz, donde el dialogo las puede cambiar luego).
  LabelOptions labelOptions;
  if (parser.isSet(labelFieldOption) || parser.isSet(labelMapSizeOption))
  {
    labelOptions.parsed = true;
    labelOptions.mapUnitsSize = parser.value(labelMapSizeOption).toDouble();
    labelOptions.fields = parser.value(labelFieldOption).split(QLatin1Char(','), Qt::SkipEmptyParts);
    for (QString &field : labelOptions.fields)
      field = field.trimmed();
    labelOptions.size = parser.value(labelSizeOption).toDouble();
    labelOptions.enabled = !parser.isSet(noLabelsOption);
    if (labelOptions.size <= 0.0)
      labelOptions.size = 10.0;
  }

  // Opciones de raster (se aplican a cada capa raster que se abra en los modos
  // sin ventana; en la interfaz se cambian con el dialogo de estilo).
  RasterOptions rasterOptions;
  if (parser.isSet(rasterStretchOption))
  {
    const QString mode = parser.value(rasterStretchOption).trimmed().toLower();
    if (mode == QStringLiteral("none"))
      rasterOptions.stretch = RasterStyle::Stretch::None;
    else if (mode == QStringLiteral("minmax"))
      rasterOptions.stretch = RasterStyle::Stretch::MinMax;
    else if (mode == QStringLiteral("percentclip"))
      rasterOptions.stretch = RasterStyle::Stretch::PercentClip;
    else
    {
      writeErr(QStringLiteral("Estiramiento no soportado: «%1». Usa none, minmax o percentclip.")
                 .arg(parser.value(rasterStretchOption)));
      return ExitUsage;
    }
    rasterOptions.stretchSet = true;
  }

  if (parser.isSet(rasterBandsOption))
  {
    const QStringList parts =
      parser.value(rasterBandsOption).split(QLatin1Char(','), Qt::SkipEmptyParts);
    if (parts.isEmpty() || parts.size() > 3)
    {
      writeErr(QStringLiteral("Bandas no validas: «%1». Ejemplo: --raster-bands 1 o --raster-bands 1,2,3")
                 .arg(parser.value(rasterBandsOption)));
      return ExitUsage;
    }

    for (const QString &part : parts)
    {
      bool ok = false;
      const int band = part.trimmed().toInt(&ok);
      if (!ok || band < 1)
      {
        writeErr(QStringLiteral("Banda no valida: «%1». Indica numeros de banda empezando en 1.").arg(part));
        return ExitUsage;
      }
      rasterOptions.bands.append(band);
    }
    rasterOptions.bandsSet = true;
  }

  if (parser.isSet(rasterOpacityOption))
  {
    bool ok = false;
    const int opacity = parser.value(rasterOpacityOption).toInt(&ok);
    if (!ok || opacity < 0 || opacity > 100)
    {
      writeErr(QStringLiteral("Opacidad no valida: «%1». Usa un valor entre 0 y 100.")
                 .arg(parser.value(rasterOpacityOption)));
      return ExitUsage;
    }
    rasterOptions.opacity = opacity;
    rasterOptions.opacitySet = true;
  }

  QStringList layerPaths = collectLayerPaths(parser);
  if (parser.isSet(layerListOption))
  {
    QString listError;
    const QStringList listed = readLayerList(parser.value(layerListOption), &listError);
    if (!listError.isEmpty())
    {
      writeErr(listError);
      return ExitFileNotFound;
    }
    for (const QString &path : listed)
    {
      if (!layerPaths.contains(path))
        layerPaths << path;
    }
    logVerbose(QStringLiteral("lista de capas: %1 rutas de %2")
                 .arg(layerPaths.size())
                 .arg(QDir::toNativeSeparators(parser.value(layerListOption))));
  }
  const QStringList projectPaths = collectProjectPaths(parser);

  // Un proyecto no es una capa: --info no lo abre y avisa de la opcion correcta.
  if (parser.isSet(infoOption) && !projectPaths.isEmpty())
  {
    writeErr(QStringLiteral("--info describe capas; para un proyecto usa: minigis --project-info --json <proyecto>"));
    return ExitUsage;
  }

  // ---------------------------------------------------------------------
  // Resumen de un proyecto de QGIS (sin ventana)
  // ---------------------------------------------------------------------
  if (parser.isSet(projectInfoOption))
  {
    if (projectPaths.size() != 1)
    {
      writeErr(QStringLiteral("Se necesita un proyecto: minigis --project-info --json <proyecto.qgz>"));
      return ExitUsage;
    }

    const QString projectPath = projectPaths.first();
    if (!QFileInfo::exists(projectPath))
    {
      writeErr(QStringLiteral("No existe el proyecto: %1").arg(QDir::toNativeSeparators(projectPath)));
      return ExitFileNotFound;
    }

    std::unique_ptr<QgisProject> project;
    Error error;
    if (!QgisProject::load(projectPath, &project, &error))
    {
      writeErr(error.toText());
      return ExitProjectFailed;
    }

    if (parser.isSet(jsonOption))
    {
      const QJsonDocument document(projectInfoJson(*project));
      writeOut(QString::fromUtf8(document.toJson(QJsonDocument::Indented)).trimmed());
    }
    else
    {
      writeOut(projectInfoText(*project));
    }
    return ExitOk;
  }

  // ---------------------------------------------------------------------
  // Guardar una copia del proyecto (sin ventana)
  // ---------------------------------------------------------------------
  if (parser.isSet(saveProjectOption))
  {
    if (projectPaths.size() != 1)
    {
      writeErr(QStringLiteral("Se necesita un proyecto: minigis --save-project <salida.qgz> <proyecto.qgz>"));
      return ExitUsage;
    }

    const QString sourcePath = projectPaths.first();
    if (!QFileInfo::exists(sourcePath))
    {
      writeErr(QStringLiteral("No existe el proyecto: %1").arg(QDir::toNativeSeparators(sourcePath)));
      return ExitFileNotFound;
    }

    const QString targetPath = parser.value(saveProjectOption).trimmed();
    if (targetPath.isEmpty() || !QgisProject::isProjectPath(targetPath))
    {
      writeErr(QStringLiteral("El destino debe ser .qgz o .qgs: «%1»").arg(targetPath));
      return ExitUsage;
    }

    std::unique_ptr<QgisProject> project;
    Error error;
    if (!QgisProject::load(sourcePath, &project, &error))
    {
      writeErr(error.toText());
      return ExitProjectFailed;
    }

    if (!project->save(targetPath, &error))
    {
      writeErr(error.toText());
      return ExitProjectFailed;
    }

    writeOut(QStringLiteral("Proyecto guardado: %1").arg(QDir::toNativeSeparators(targetPath)));
    return ExitOk;
  }

  // ---------------------------------------------------------------------
  // Contrato del proyecto (sin ventana)
  // ---------------------------------------------------------------------
  if (parser.isSet(checkProjectOption))
  {
    if (projectPaths.size() != 1)
    {
      writeErr(QStringLiteral("Se necesita un proyecto: minigis --check-project <proyecto.qgz>"));
      return ExitUsage;
    }
    return checkProject(projectPaths.first(), parser.isSet(jsonOption));
  }

  // ---------------------------------------------------------------------
  // Diagnostico del indice de envolventes (sin ventana)
  // ---------------------------------------------------------------------
  if (parser.isSet(indexShpOption))
  {
    const QString path = parser.value(indexShpOption);
    if (!QFileInfo::exists(path))
    {
      writeErr(QStringLiteral("No existe el archivo: %1").arg(QDir::toNativeSeparators(path)));
      return ExitFileNotFound;
    }

    return inspectShapefileIndex(path, parser.isSet(jsonOption));
  }

  // ---------------------------------------------------------------------
  // Comprobacion de redibujado (simbologia y visibilidad)
  // ---------------------------------------------------------------------
  // Captura del dialogo de etiquetas: permite revisar la interfaz sin abrirla a
  // mano (util para comprobar el diseno y para las capturas de la documentacion).
  if (parser.isSet(snapshotDialogOption))
  {
    if (layerPaths.isEmpty())
    {
      writeErr(QStringLiteral("Se necesita una capa: minigis --snapshot-dialog d.png -l capa.shp"));
      return ExitUsage;
    }

    Error error;
    const std::shared_ptr<VectorLayer> layer = VectorLayer::open(layerPaths.first(), &error);
    if (!layer)
    {
      writeErr(error.toText());
      return ExitOpenFailed;
    }

    LabelStyle style = layer->labelStyle();
    if (!style.enabled && !layer->fields().isEmpty())
    {
      style.enabled = true;
      style.fields = QStringList {layer->fields().first().name};
    }

    applyLabelOptions(layer, labelOptions);
    style = layer->labelStyle();

    // Escala de referencia: la que tendria el mapa encuadrado en la ventana. El
    // dialogo la necesita para traducir entre puntos y unidades del mapa.
    const Rectangle layerExtent = layer->extentInEpsg(4326);
    const double referenceScale =
      layerExtent.isValid() ? layerExtent.width() / 900.0 : 1.0;

    LabelDialog dialog(layer->name(), layer->fields(), style, referenceScale, nullptr);
    dialog.resize(880, 720);
    dialog.show();
    QCoreApplication::processEvents();

    const QString dialogPath = parser.value(snapshotDialogOption);
    if (!dialog.grab().save(dialogPath))
    {
      writeErr(QStringLiteral("No se pudo escribir la imagen: %1").arg(QDir::toNativeSeparators(dialogPath)));
      return ExitRenderFailed;
    }

    writeOut(QStringLiteral("Imagen escrita: %1").arg(QDir::toNativeSeparators(dialogPath)));
    return ExitOk;
  }

  // Captura del dialogo de estilo raster: permite revisar el diseno sin abrir
  // la aplicacion (mismo patron que --snapshot-dialog para etiquetas).
  if (parser.isSet(snapshotRasterDialogOption))
  {
    if (layerPaths.isEmpty())
    {
      writeErr(QStringLiteral("Se necesita un raster: minigis --snapshot-raster-dialog d.png -l capa.tif"));
      return ExitUsage;
    }

    const QString path = layerPaths.first();
    if (!QFileInfo::exists(path))
    {
      writeErr(QStringLiteral("No existe el archivo: %1").arg(QDir::toNativeSeparators(path)));
      return ExitFileNotFound;
    }

    Error error;
    const std::shared_ptr<RasterLayer> raster = RasterLayer::open(path, &error);
    if (!raster)
    {
      writeErr(error.toText());
      return ExitOpenFailed;
    }

    applyRasterOptions(raster, rasterOptions);

    RasterStyleDialog dialog(raster->name(), raster->bandLabels(), raster->style(), nullptr);
    dialog.resize(560, 520);
    dialog.show();
    QCoreApplication::processEvents();

    const QString dialogPath = parser.value(snapshotRasterDialogOption);
    if (!dialog.grab().save(dialogPath))
    {
      writeErr(QStringLiteral("No se pudo escribir la imagen: %1").arg(QDir::toNativeSeparators(dialogPath)));
      return ExitRenderFailed;
    }

    writeOut(QStringLiteral("Imagen escrita: %1").arg(QDir::toNativeSeparators(dialogPath)));
    return ExitOk;
  }

  // Captura de la ventana de progreso de un mosaico: carga de verdad las hojas
  // indicadas (para que el avance sea real) y captura el dialogo al terminar.
  if (parser.isSet(snapshotProgressOption))
  {
    if (layerPaths.isEmpty())
    {
      writeErr(QStringLiteral("Se necesita al menos una hoja:"));
      writeErr(QStringLiteral("  minigis --snapshot-progress progreso.png -l hoja_1.tif -l hoja_2.tif"));
      return ExitUsage;
    }

    LoadProgressDialog dialog;
    dialog.setPhase(QStringLiteral("Cargando imagenes"));
    dialog.setProgress(0, QStringLiteral("Abriendo %1 hojas...").arg(layerPaths.size()));
    dialog.show();

    MosaicLoader loader;
    QObject::connect(&loader, &MosaicLoader::progressChanged, &dialog,
                     [&dialog](int percent, const QString &message, const QString &currentPath) {
                       dialog.setProgress(percent, message);
                       dialog.setDetail(QFileInfo(currentPath).fileName());
                     });
    QObject::connect(&loader, &MosaicLoader::finished, &dialog,
                     [&dialog](int loaded, int, bool) {
                       dialog.setProgress(100, QStringLiteral("%1 hojas cargadas").arg(loaded));
                       dialog.setDetail(QStringLiteral("Preparando la replica..."));
                     });

    QEventLoop loop;
    QObject::connect(&loader, &MosaicLoader::finished, &loop, &QEventLoop::quit);
    loader.start(layerPaths);
    loop.exec();
    QCoreApplication::processEvents();

    const QString dialogPath = parser.value(snapshotProgressOption);
    if (!dialog.grab().save(dialogPath))
    {
      writeErr(QStringLiteral("No se pudo escribir la imagen: %1").arg(QDir::toNativeSeparators(dialogPath)));
      return ExitRenderFailed;
    }

    writeOut(QStringLiteral("Imagen escrita: %1 (progreso %2 %: %3)")
               .arg(QDir::toNativeSeparators(dialogPath))
               .arg(dialog.percent())
               .arg(dialog.message()));
    return ExitOk;
  }

  // Diagnostico del dibujado raster (sin ventana).
  if (parser.isSet(checkRasterOption))
  {
    QSize checkSize(900, 600);
    if (parser.isSet(sizeOption) && !parseSize(parser.value(sizeOption), &checkSize))
    {
      writeErr(QStringLiteral("Tamano no valido: «%1». Ejemplo: --size 1200x800").arg(parser.value(sizeOption)));
      return ExitUsage;
    }

    return checkRaster(layerPaths, checkSize, parser.isSet(jsonOption));
  }

  // Diagnostico del mosaico (sin ventana).
  if (parser.isSet(checkMosaicOption))
  {
    QSize checkSize(900, 600);
    if (parser.isSet(sizeOption) && !parseSize(parser.value(sizeOption), &checkSize))
    {
      writeErr(QStringLiteral("Tamano no valido: «%1». Ejemplo: --size 1200x800").arg(parser.value(sizeOption)));
      return ExitUsage;
    }

    MosaicReplicaOptions replicaOptions;
    replicaOptions.cacheDir = parser.value(mosaicCacheOption).trimmed();
    replicaOptions.enabled = !parser.isSet(noMosaicReplicaOption);

    return checkMosaic(layerPaths, checkSize, parser.isSet(jsonOption), replicaOptions);
  }

  if (parser.isSet(checkLayersOption))
  {
    if (layerPaths.isEmpty())
    {
      writeErr(QStringLiteral("Se necesita un archivo: minigis --check-layers -l capa.gpkg"));
      return ExitUsage;
    }

    return checkLayers(layerPaths, parser.isSet(jsonOption));
  }

  if (parser.isSet(checkGridOption))
  {
    QSize checkSize(800, 600);
    if (parser.isSet(sizeOption) && !parseSize(parser.value(sizeOption), &checkSize))
    {
      writeErr(QStringLiteral("Tamano no valido: «%1». Ejemplo: --size 900x600").arg(parser.value(sizeOption)));
      return ExitUsage;
    }

    return checkGrid(checkSize, parser.isSet(jsonOption));
  }

  if (parser.isSet(checkIdentifyOption))
  {
    if (layerPaths.isEmpty())
    {
      writeErr(QStringLiteral("Se necesitan las capas de ejemplo: minigis --check-identify "
                              "-l parcels.shp -l cities.shp -l ortho_rgb.tif"));
      return ExitUsage;
    }

    return checkIdentify(layerPaths, parser.isSet(jsonOption));
  }

  if (parser.isSet(checkLabelsOption) || parser.isSet(checkRefreshOption))
  {
    const bool labels = parser.isSet(checkLabelsOption);
    QSize checkSize(600, 400);
    if (!parseSize(parser.value(sizeOption), &checkSize))
    {
      writeErr(QStringLiteral("Tamano no valido: «%1». Ejemplo: --size 900x600").arg(parser.value(sizeOption)));
      return ExitUsage;
    }

    if (layerPaths.isEmpty())
    {
      writeErr(QStringLiteral("Se necesita una capa, por ejemplo:"));
      writeErr(QStringLiteral("  minigis --check-refresh -l data/sample/shapefiles/parcels.shp"));
      return ExitUsage;
    }

    return labels ? checkLabels(layerPaths, checkSize, parser.isSet(jsonOption))
                  : checkRefresh(layerPaths, checkSize, parser.isSet(jsonOption));
  }

  // ---------------------------------------------------------------------
  // Banco de pruebas de rendimiento (sin ventana)
  // ---------------------------------------------------------------------
  if (parser.isSet(benchOption))
  {
    if (layerPaths.isEmpty())
    {
      writeErr(QStringLiteral("Se necesita al menos una capa, por ejemplo:"));
      writeErr(QStringLiteral("  minigis --bench 40 --layer mapa.gpkg --size 1200x800"));
      return ExitUsage;
    }

    BenchRequest request;
    request.layerPaths = layerPaths;
    // Con una lista de capas, los raster se miden como el mosaico que vera el
    // usuario, no como N capas sueltas.
    request.rasterMosaic = parser.isSet(layerListOption);
    request.frames = parser.value(benchOption).toInt();
    request.scenario = parser.value(benchScenarioOption).toLower();
    request.renderer = parser.value(rendererOption).toLower();
    request.budgetMs = parser.value(benchBudgetOption).toLongLong();
    request.vertexBudget = parser.value(vertexBudgetOption).toLongLong();
    request.readBudget = parser.value(readBudgetOption).toLongLong();
    request.maxFeatures = parser.value(maxFeaturesOption).toLongLong();
    request.labels = labelOptions;
    request.spatialFilter = parser.isSet(spatialFilterOption);
    request.asJson = parser.isSet(jsonOption);
    request.pgNoIndex = pgNoIndex;

    if (request.frames <= 0)
    {
      writeErr(QStringLiteral("El numero de cuadros debe ser mayor que cero: %1").arg(parser.value(benchOption)));
      return ExitUsage;
    }

    if (request.scenario != QStringLiteral("pan") && request.scenario != QStringLiteral("zoom")
        && request.scenario != QStringLiteral("mixed"))
    {
      writeErr(QStringLiteral("Escenario no soportado: «%1». Usa pan, zoom o mixed.").arg(request.scenario));
      return ExitUsage;
    }

    if (request.renderer != QStringLiteral("auto") && request.renderer != QStringLiteral("legacy")
        && request.renderer != QStringLiteral("fast"))
    {
      writeErr(QStringLiteral("Motor no soportado: «%1». Usa auto, legacy o fast.").arg(request.renderer));
      return ExitUsage;
    }

    if (!parseSize(parser.value(sizeOption), &request.size))
    {
      writeErr(QStringLiteral("Tamano no valido: «%1». Ejemplo: --size 1600x900").arg(parser.value(sizeOption)));
      return ExitUsage;
    }

    if (!parseEpsg(parser.value(crsOption), &request.destinationEpsg))
    {
      writeErr(QStringLiteral("SRC no valido: «%1». Ejemplo: --crs EPSG:25830").arg(parser.value(crsOption)));
      return ExitUsage;
    }

    if (parser.isSet(extentOption) && !parseExtent(parser.value(extentOption), &request.extent))
    {
      writeErr(QStringLiteral("Extension no valida: «%1». Ejemplo: --extent -4,40,-3,41").arg(parser.value(extentOption)));
      return ExitUsage;
    }

    return runBenchmark(request);
  }

  // ---------------------------------------------------------------------
  // Diagnostico de KML/KMZ (sin ventana)
  // ---------------------------------------------------------------------
  // Comprueba que el archivo se lee completo: cuenta los elementos con la API C
  // de OGR y los compara con los que conserva el almacen de geometrias. Es la
  // unica forma de detectar un elemento perdido sin mirar una imagen: el mapa
  // sale igual de "bien" con un poligono de menos.
  if (parser.isSet(checkKmlOption))
  {
    if (layerPaths.size() != 1)
    {
      writeErr(QStringLiteral("Se necesita exactamente un archivo KML o KMZ, por ejemplo:"));
      writeErr(QStringLiteral("  minigis --check-kml data/sample/kml/mixto.kml --json"));
      return ExitUsage;
    }

    const QString path = layerPaths.first();
    if (!QFileInfo::exists(path))
    {
      writeErr(QStringLiteral("No existe el archivo: %1").arg(QDir::toNativeSeparators(path)));
      return ExitFileNotFound;
    }

    Error kmlError;
    KmlReport report;
    if (!inspectKml(path, &report, &kmlError))
    {
      writeErr(kmlError.toText());
      return ExitOpenFailed;
    }

    if (report.layers.isEmpty())
    {
      writeErr(QStringLiteral("«%1» no contiene capas vectoriales.")
                 .arg(QDir::toNativeSeparators(path)));
      return ExitNoLayers;
    }

    if (parser.isSet(jsonOption))
      writeOut(QString::fromUtf8(QJsonDocument(report.toJson()).toJson(QJsonDocument::Indented)));
    else
      writeOut(report.toText());

    return report.ok() ? ExitOk : ExitRenderFailed;
  }

  // ---------------------------------------------------------------------
  // Diagnostico de GeoParquet (sin ventana)
  // ---------------------------------------------------------------------
  // Mismo contrato que --check-kml: cuenta lo que entrega OGR, construye el
  // almacen de geometrias y compara. Un elemento perdido por el camino rompe la
  // comprobacion en vez de pasar inadvertido en el mapa.
  if (parser.isSet(checkGeoParquetOption))
  {
    if (layerPaths.size() != 1)
    {
      writeErr(QStringLiteral("Se necesita exactamente un archivo GeoParquet, por ejemplo:"));
      writeErr(QStringLiteral("  minigis --check-geoparquet -l data/sample/geoparquet/parcels.parquet --json"));
      return ExitUsage;
    }

    const QString path = layerPaths.first();
    if (!QFileInfo::exists(path))
    {
      writeErr(QStringLiteral("No existe el archivo: %1").arg(QDir::toNativeSeparators(path)));
      return ExitFileNotFound;
    }

    Error geoParquetError;
    VectorOpenIssue issue = VectorOpenIssue::None;
    GeoParquetReport report;
    if (!inspectGeoParquet(path, &report, &geoParquetError, &issue))
    {
      writeErr(geoParquetError.toText());
      return issue == VectorOpenIssue::NoGeometry ? ExitNoLayers : ExitOpenFailed;
    }

    if (report.layers.isEmpty())
    {
      writeErr(QStringLiteral("«%1» no contiene capas vectoriales.")
                 .arg(QDir::toNativeSeparators(path)));
      return ExitNoLayers;
    }

    if (parser.isSet(jsonOption))
      writeOut(QString::fromUtf8(QJsonDocument(report.toJson()).toJson(QJsonDocument::Indented)));
    else
      writeOut(report.toText());

    return report.ok() ? ExitOk : ExitRenderFailed;
  }

  // ---------------------------------------------------------------------
  // Diagnostico de un esquema PostGIS (sin ventana)
  // ---------------------------------------------------------------------
  if (parser.isSet(checkPgOption))
  {
    if (layerPaths.size() != 1)
    {
      writeErr(QStringLiteral("Se necesita un esquema PostGIS:"));
      writeErr(QStringLiteral("  minigis --check-pg -l \"pg:dataware_FDAC/mgn_2025\" --json"));
      return ExitUsage;
    }

    const QString path = layerPaths.first();
    PgSource source;
    Error parseError;
    if (!PgSource::looksLike(path) || !PgSource::parse(path, &source, &parseError)
        || source.hasTable())
    {
      writeErr(QStringLiteral("«%1» no es un esquema PostGIS.").arg(path));
      writeErr(QStringLiteral("Formato: pg:conexion/esquema, por ejemplo pg:dataware_FDAC/mgn_2025"));
      return ExitUsage;
    }

    const PgCheckReport report = checkPgSchema(source);
    if (parser.isSet(jsonOption))
    {
      const QJsonDocument document(report.toJson());
      writeOut(QString::fromUtf8(document.toJson(QJsonDocument::Indented)).trimmed());
    }
    else
    {
      writeOut(report.toText());
    }

    if (report.ok)
      return ExitOk;
    if (report.failure != PgFailure::None)
      return exitCodeForPgFailure(report.failure);
    return report.tables.isEmpty() ? ExitNoLayers : ExitOpenFailed;
  }

  // ---------------------------------------------------------------------
  // Captura del dialogo PostGIS (sin ventana y sin servidor)
  // ---------------------------------------------------------------------
  if (parser.isSet(snapshotPgDialogOption))
  {
    // Sin auto-conexion: la captura no debe tocar la red ni depender del perfil.
    PostgisDialog dialog(nullptr, false);
    dialog.setCatalogPath(PgConnectionCatalog::resolvePath(PgConnectionCatalog::explicitPath()));
    dialog.resize(820, 600);
    dialog.show();
    QCoreApplication::processEvents();

    const QString dialogPath = parser.value(snapshotPgDialogOption);
    if (!dialog.grab().save(dialogPath))
    {
      writeErr(QStringLiteral("No se pudo escribir la imagen: %1")
                 .arg(QDir::toNativeSeparators(dialogPath)));
      return ExitRenderFailed;
    }

    writeOut(QStringLiteral("Imagen escrita: %1").arg(QDir::toNativeSeparators(dialogPath)));
    return ExitOk;
  }

  // ---------------------------------------------------------------------
  // Modo informacion (sin ventana)
  // ---------------------------------------------------------------------
  if (parser.isSet(infoOption))
  {
    if (layerPaths.isEmpty())
    {
      writeErr(QStringLiteral("Se necesita al menos una capa, por ejemplo:"));
      writeErr(QStringLiteral("  minigis --info --layer data/sample/shapefiles/cities.shp"));
      return ExitUsage;
    }

    QJsonArray jsonLayers;

    // Con --layer-list la seleccion se declara como UNA cobertura: se informa
    // del mosaico, no de una capa por hoja. Con -l no cambia nada (cada archivo
    // sigue siendo una capa suelta, como siempre).
    if (parser.isSet(layerListOption))
    {
      const std::shared_ptr<RasterMosaic> mosaic = RasterMosaic::create(4326);
      for (const QString &path : layerPaths)
      {
        Error error;
        const std::shared_ptr<RasterLayer> raster = RasterLayer::open(path, &error);
        if (!raster)
        {
          writeErr(error.toText());
          return ExitOpenFailed;
        }

        if (!mosaic->addTile(raster, &error))
        {
          writeErr(error.toText());
          return ExitOpenFailed;
        }
      }

      const Rectangle extent = mosaic->extentInEpsg(4326);
      if (parser.isSet(jsonOption))
      {
        QJsonObject entry;
        entry.insert(QStringLiteral("type"), QStringLiteral("mosaic"));
        entry.insert(QStringLiteral("name"), mosaic->name());
        entry.insert(QStringLiteral("tiles"), mosaic->tileCount());
        entry.insert(QStringLiteral("width"), 0);
        entry.insert(QStringLiteral("height"), 0);
        entry.insert(QStringLiteral("epsg"), 4326);
        QJsonObject crs;
        crs.insert(QStringLiteral("description"), QStringLiteral("EPSG:4326 - WGS 84"));
        crs.insert(QStringLiteral("epsg"), 4326);
        entry.insert(QStringLiteral("crs"), crs);
        QJsonArray extentArray;
        for (double value : {extent.xMin(), extent.yMin(), extent.xMax(), extent.yMax()})
          extentArray.append(roundedForJson(value));
        entry.insert(QStringLiteral("extent"), extentArray);
        jsonLayers.append(entry);
      }
      else
      {
        writeOut(QStringLiteral("Mosaico     : %1").arg(mosaic->name()));
        writeOut(QStringLiteral("Hojas       : %1").arg(mosaic->tileCount()));
        writeOut(QStringLiteral("Extension   : %1").arg(extent.toString()));
        writeOut(QStringLiteral("SRC         : EPSG:4326"));
      }

      if (parser.isSet(jsonOption))
      {
        QJsonObject root;
        root.insert(QStringLiteral("layers"), jsonLayers);
        writeOut(QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented)));
      }
      return ExitOk;
    }

    for (const QString &path : layerPaths)
    {
      if (!sourceExists(path))
      {
        writeErr(QStringLiteral("No existe el archivo: %1").arg(QDir::toNativeSeparators(path)));
        return ExitFileNotFound;
      }

      // Un archivo puede contener varias capas vectoriales (un GeoPackage): se
      // informa de todas, no solo de la primera. Una fuente pg: siempre trae una.
      Error listError;
      PgFailure listFailure = PgFailure::None;
      const QStringList names = VectorLayer::layerNames(path, &listError, &listFailure);
      if (!names.isEmpty())
      {
        for (int index = 0; index < names.size(); ++index)
        {
          Error error;
          PgFailure layerFailure = PgFailure::None;
          VectorOpenIssue layerIssue = VectorOpenIssue::None;
          const std::shared_ptr<VectorLayer> layer =
            VectorLayer::open(path, index, &error, &layerFailure, &layerIssue);
          if (!layer)
          {
            writeErr(error.toText());
            if (layerIssue == VectorOpenIssue::NoGeometry)
              return ExitNoLayers;
            return layerFailure == PgFailure::None ? ExitOpenFailed
                                                   : exitCodeForPgFailure(layerFailure);
          }

          if (parser.isSet(jsonOption))
            jsonLayers.append(layerInfoJson(*layer));
          else
            writeOut(layerInfoText(*layer));
        }
        continue;
      }

      // Una fuente pg: no tiene sentido intentarla como raster: se informa del
      // fallo de conexion con su causa y su accion.
      if (PgSource::looksLike(path))
      {
        if (!listError.isEmpty())
          writeErr(listError.toText());
        return listFailure == PgFailure::None ? ExitOpenFailed : exitCodeForPgFailure(listFailure);
      }

      // No era vectorial: se intenta como raster. El orden importa: un
      // GeoPackage con las dos cosas se informa como vectorial (documentado).
      Error rasterError;
      const std::shared_ptr<RasterLayer> raster = RasterLayer::open(path, &rasterError);
      if (raster)
      {
        if (parser.isSet(jsonOption))
          jsonLayers.append(rasterInfoJson(*raster));
        else
          writeOut(rasterInfoText(*raster));

        // Diagnostico: extension ya reproyectada al SRC del lienzo, para
        // comprobar el encuadre sin abrir la ventana (-V).
        logVerbose(QStringLiteral("%1: extension en EPSG:4326 = %2")
                     .arg(raster->name(), raster->extentInEpsg(4326).toString()));
        for (int band = 1; band <= raster->bandCount(); ++band)
        {
          const RasterLayer::BandStats &stats = raster->bandStats(band);
          if (stats.valid)
            logVerbose(QStringLiteral("%1: banda %2 rango [%3, %4], percentiles [%5, %6]")
                         .arg(raster->name())
                         .arg(band)
                         .arg(stats.min)
                         .arg(stats.max)
                         .arg(stats.p2)
                         .arg(stats.p98));
        }
        continue;
      }

      writeErr(listError.toText());
      return ExitOpenFailed;
    }

    if (parser.isSet(jsonOption))
    {
      QJsonObject root;
      root.insert(QStringLiteral("layers"), jsonLayers);
      writeOut(QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented)));
    }

    return ExitOk;
  }

  // ---------------------------------------------------------------------
  // Consulta puntual (sin ventana y sin dibujar)
  // ---------------------------------------------------------------------
  const bool snapshotRequested = parser.isSet(snapshotOption) || parser.isSet(snapshotWindowOption);
  if (hasIdentifyPoint && !snapshotRequested)
  {
    QSize identifySize(1200, 800);
    if (!parseSize(parser.value(sizeOption), &identifySize))
    {
      writeErr(QStringLiteral("Tamano no valido: «%1». Ejemplo: --size 1600x900").arg(parser.value(sizeOption)));
      return ExitUsage;
    }

    int identifyEpsg = 4326;
    if (!parseEpsg(parser.value(crsOption), &identifyEpsg))
    {
      writeErr(QStringLiteral("SRC no valido: «%1». Ejemplo: --crs EPSG:25830").arg(parser.value(crsOption)));
      return ExitUsage;
    }

    Rectangle identifyExtent;
    if (parser.isSet(extentOption) && !parseExtent(parser.value(extentOption), &identifyExtent))
    {
      writeErr(QStringLiteral("Extension no valida: «%1». Ejemplo: --extent -4,40,-3,41")
                 .arg(parser.value(extentOption)));
      return ExitUsage;
    }

    return runIdentifyAt(layerPaths, identifyPoint, identifyRadiusPixels, identifyLayerName, identifyExtent,
                         identifySize, identifyEpsg, parser.isSet(jsonOption));
  }

  // ---------------------------------------------------------------------
  // Modos de captura (sin ventana visible)
  // ---------------------------------------------------------------------
  if (snapshotRequested)
  {
    QSize imageSize(1200, 800);
    if (!parseSize(parser.value(sizeOption), &imageSize))
    {
      writeErr(QStringLiteral("Tamano no valido: «%1». Ejemplo: --size 1600x900").arg(parser.value(sizeOption)));
      return ExitUsage;
    }

    int destinationEpsg = 4326;
    if (!parseEpsg(parser.value(crsOption), &destinationEpsg))
    {
      writeErr(QStringLiteral("SRC no valido: «%1». Ejemplo: --crs EPSG:25830").arg(parser.value(crsOption)));
      return ExitUsage;
    }

    Rectangle requestedExtent;
    if (parser.isSet(extentOption) && !parseExtent(parser.value(extentOption), &requestedExtent))
    {
      writeErr(QStringLiteral("Extension no valida: «%1». Ejemplo: --extent -4,40,-3,41").arg(parser.value(extentOption)));
      return ExitUsage;
    }

    qint64 maxFeatures = 0;
    if (parser.isSet(maxFeaturesOption))
      maxFeatures = parser.value(maxFeaturesOption).toLongLong();

    if (parser.isSet(snapshotWindowOption))
    {
      // Se construye la ventana completa: valida paneles, modelo de atributos y
      // menus. Sin restaurar la configuracion guardada, para que la captura
      // respete --size y no modifique los ajustes del usuario.
      MainWindow window(nullptr, false);
      window.resize(imageSize);
      window.canvas()->setDestinationEpsg(destinationEpsg);
      window.canvas()->setMaximumFeaturesPerLayer(maxFeatures);

      window.show();
      QApplication::processEvents();

      // La interfaz carga en segundo plano (con barra de progreso); aqui se
      // espera a que termine procesando eventos, igual que en uso interactivo.
      if (!projectPaths.isEmpty())
      {
        if (!window.openProject(projectPaths.first()))
          return ExitProjectFailed;
        // --crs explicito manda sobre el SRC del proyecto (para capturas).
        if (parser.isSet(crsOption))
          window.canvas()->setDestinationEpsg(destinationEpsg);
      }
      else
      {
        window.loadPaths(layerPaths);
      }
      if (!window.waitForLoading(300000))
      {
        writeErr(QStringLiteral("La carga de capas no termino a tiempo."));
        return ExitOpenFailed;
      }

      const int opened = static_cast<int>(window.canvas()->layers().size()
                                          + window.canvas()->rasterLayers().size()
                                          + window.canvas()->mosaics().size());
      if (opened == 0)
      {
        writeErr(QStringLiteral("No hay capas que capturar: indica una con --layer <archivo> o como argumento."));
        return ExitNoLayers;
      }

      // Etiquetas pedidas por linea de comandos (la interfaz las puede cambiar
      // despues con el dialogo); en un proyecto se respetan las del proyecto.
      if (labelOptions.parsed)
      {
        for (const std::shared_ptr<VectorLayer> &layer : window.canvas()->layers())
          applyLabelOptions(layer, labelOptions);
      }

      // La tabla de atributos permite comprobar de un vistazo que los valores se
      // leen bien (que es justo lo que se rompio con las capas indexadas).
      if (parser.isSet(withAttributesOption))
      {
        window.showAttributeTable(true);
        QApplication::processEvents();
      }

      // Deja que el layout de la ventana (paneles, docks) fije el tamano final
      // del lienzo antes de encuadrar: si no, el zoom se calcula con un tamano
      // provisional y el mapa queda descentrado. Se procesan eventos hasta que
      // el tamano se estabiliza.
      QSize lastCanvasSize;
      for (int iteration = 0; iteration < 5 && window.canvas()->size() != lastCanvasSize; ++iteration)
      {
        lastCanvasSize = window.canvas()->size();
        QApplication::processEvents();
      }

      if (requestedExtent.isValid())
        window.canvas()->setExtent(requestedExtent);
      else if (projectPaths.isEmpty())
        window.canvas()->zoomToFullExtent();

      // Identificar antes de la captura: deja el panel lleno y el marcador.
      if (hasIdentifyPoint)
      {
        window.identifyAtMapPoint(identifyPoint);
        QApplication::processEvents();
      }

      QApplication::processEvents();

      const QString outputPath = parser.value(snapshotWindowOption);
      const QImage image = window.grab().toImage();
      if (image.isNull() || !image.save(outputPath, "PNG"))
      {
        writeErr(QStringLiteral("No se pudo escribir la imagen en %1").arg(QDir::toNativeSeparators(outputPath)));
        return ExitRenderFailed;
      }

      writeOut(QStringLiteral("Captura de interfaz escrita: %1 (%2x%3)")
                 .arg(QDir::toNativeSeparators(outputPath))
                 .arg(image.width())
                 .arg(image.height()));
      return ExitOk;
    }

    // Render del mapa (solo lienzo), con el tamano exacto pedido.
    const bool useStore = (parser.value(rendererOption).toLower() != QStringLiteral("legacy"));
    MapCanvas canvas;
    canvas.setDestinationEpsg(destinationEpsg);
    canvas.setMaximumFeaturesPerLayer(maxFeatures);
    canvas.setVertexBudget(parser.value(vertexBudgetOption).toLongLong());
    canvas.setReadBudget(parser.value(readBudgetOption).toLongLong());
    canvas.setRendererBackend(useStore ? MapCanvas::RendererBackend::Fast
                                       : MapCanvas::RendererBackend::Legacy);
    canvas.setUseSpatialFilter(parser.isSet(spatialFilterOption));
    canvas.resize(imageSize);

    int opened = 0;
    for (const QString &path : layerPaths)
    {
      if (!sourceExists(path))
      {
        writeErr(QStringLiteral("No existe el archivo: %1").arg(QDir::toNativeSeparators(path)));
        return ExitFileNotFound;
      }

      // Un archivo puede contener varias capas (un GeoPackage): se dibujan
      // todas, igual que hace la interfaz al abrirlo.
      Error listError;
      PgFailure listFailure = PgFailure::None;
      const QStringList names = VectorLayer::layerNames(path, &listError, &listFailure);
      if (!names.isEmpty())
      {
        for (int index = 0; index < names.size(); ++index)
        {
          Error error;
          PgFailure layerFailure = PgFailure::None;
          VectorOpenIssue layerIssue = VectorOpenIssue::None;
          const std::shared_ptr<VectorLayer> layer =
            VectorLayer::open(path, index, &error, &layerFailure, &layerIssue);
          if (!layer)
          {
            writeErr(error.toText());
            if (layerIssue == VectorOpenIssue::NoGeometry)
              return ExitNoLayers;
            return layerFailure == PgFailure::None ? ExitOpenFailed
                                                   : exitCodeForPgFailure(layerFailure);
          }

          applyLabelOptions(layer, labelOptions);
          const bool layerStore = useStore && !(pgNoIndex && layer->isPostgis());
          attachGeometryStore(layer, destinationEpsg, layerStore);
          canvas.addLayer(layer, opened == 0);
          ++opened;
          logVerbose(QStringLiteral("capa cargada: %1 (%2 elementos)").arg(layer->name()).arg(layer->featureCount()));
        }
        continue;
      }

      if (PgSource::looksLike(path))
      {
        if (!listError.isEmpty())
          writeErr(listError.toText());
        return listFailure == PgFailure::None ? ExitOpenFailed : exitCodeForPgFailure(listFailure);
      }

      Error rasterError;
      const std::shared_ptr<RasterLayer> raster = RasterLayer::open(path, &rasterError);
      if (!raster)
      {
        writeErr(listError.toText());
        return ExitOpenFailed;
      }

      for (int band : rasterOptions.bands)
      {
        if (band < 1 || band > raster->bandCount())
        {
          writeErr(QStringLiteral("La banda %1 no existe en «%2» (tiene %3 bandas).")
                     .arg(band)
                     .arg(raster->name())
                     .arg(raster->bandCount()));
          return ExitUsage;
        }
      }
      applyRasterOptions(raster, rasterOptions);

      canvas.addRasterLayer(raster, opened == 0);
      ++opened;
      logVerbose(QStringLiteral("raster cargado: %1 (%2x%3, %4 bandas)")
                   .arg(raster->name())
                   .arg(raster->width())
                   .arg(raster->height())
                   .arg(raster->bandCount()));
    }

    if (opened == 0)
    {
      writeErr(QStringLiteral("No hay capas que renderizar: indica una con --layer <archivo> o como argumento."));
      return ExitNoLayers;
    }

    if (requestedExtent.isValid())
      canvas.setExtent(requestedExtent);
    else
      canvas.zoomToFullExtent();

    // El marcador del clic y el resalte del primer resultado aparecen en la
    // captura del lienzo, igual que en --identify-at.
    if (hasIdentifyPoint)
    {
      canvas.setIdentifyMarker(identifyPoint);

      IdentifyResult snapshotResult;
      QString snapshotError;
      if (!identifyOnCanvas(canvas, identifyPoint, identifyRadiusPixels, identifyLayerName,
                            destinationEpsg, &snapshotResult, &snapshotError))
      {
        writeErr(snapshotError);
        return ExitUsage;
      }
    }

    const QString outputPath = parser.value(snapshotOption);
    const QImage image = canvas.renderToImage(imageSize);
    {
      const LabelRenderer::FrameStats &labels = canvas.labelFrameStats();
      logVerbose(QStringLiteral("etiquetas: %1 colocadas, %2 sin campo, %3 por solape, %4 repetidas, "
                                "%5 por tamano, %6 candidatos, %7 lecturas de atributos, %8 ms, %9 sin contornos")
                   .arg(labels.placed).arg(labels.skippedEmpty).arg(labels.skippedCollision)
                   .arg(labels.skippedDuplicate).arg(labels.skippedSmall).arg(labels.candidates)
                   .arg(labels.valueReads).arg(labels.paintMs).arg(labels.textFallbacks));
    }
    if (image.isNull() || !image.save(outputPath, "PNG"))
    {
      writeErr(QStringLiteral("No se pudo escribir la imagen en %1").arg(QDir::toNativeSeparators(outputPath)));
      return ExitRenderFailed;
    }

    writeOut(QStringLiteral("Imagen escrita: %1 (%2x%3, render %4 ms)")
               .arg(QDir::toNativeSeparators(outputPath))
               .arg(image.width())
               .arg(image.height())
               .arg(canvas.lastRenderMilliseconds()));
    return ExitOk;
  }

  // ---------------------------------------------------------------------
  // Interfaz grafica
  // ---------------------------------------------------------------------
  MainWindow window;
  window.show();

  QStringList looseLayers;
  for (const QString &path : layerPaths)
  {
    if (!QgisProject::isProjectPath(path))
      looseLayers << path;
  }

  if (!projectPaths.isEmpty())
    window.openProject(projectPaths.first());

  if (!looseLayers.isEmpty())
    window.loadPaths(looseLayers);

  return app.exec();
}
