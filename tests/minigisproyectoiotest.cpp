/**
 * Prueba de las piezas de persistencia: arbol XML y ZIP de un proyecto QGIS.
 *
 * Comprueba sin ventana que:
 *   * un .qgz real se lee y contiene su .qgs;
 *   * el XML se puede volver a serializar sin perder el nodo desconocido;
 *   * un ZIP escrito por MiniGIS se puede volver a leer con las mismas entradas.
 *
 * Uso: minigisproyectoiotest <proyecto.qgz> <salida.qgz>
 */

#include "minigisgdalinit.h"
#include "minigisqgisproject.h"
#include "minigiscrs.h"
#include "minigisvectorlayer.h"
#include "minigisxmltree.h"
#include "minigisziparchive.h"

#include <QColor>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>

#include <ogr_spatialref.h>

#include <cmath>
#include <memory>

#include <cstdio>

using namespace minigis;

namespace
{

int fail(const QString &message)
{
  std::fprintf(stderr, "[FALLO] %s\n", message.toUtf8().constData());
  return 1;
}

} // namespace

int main(int argc, char *argv[])
{
  if (argc < 3)
    return fail(QStringLiteral("Uso: minigisproyectoiotest <proyecto.qgz> <salida.qgz>"));

  const QString source = QString::fromLocal8Bit(argv[1]);
  const QString target = QString::fromLocal8Bit(argv[2]);

  initializeGdal();

  Error error;
  QVector<ZipEntry> entries;
  if (!ZipArchive::read(source, &entries, &error))
    return fail(error.message);

  const QString projectEntry = ZipArchive::projectEntryName(entries);
  if (projectEntry.isEmpty())
    return fail(QStringLiteral("El .qgz no contiene ninguna entrada .qgs"));

  QByteArray projectXml;
  for (const ZipEntry &entry : entries)
  {
    if (entry.name == projectEntry)
      projectXml = entry.data;
  }

  XmlNode document;
  if (!XmlNode::parse(projectXml, &document, &error))
    return fail(error.message);
  if (document.name() != QStringLiteral("qgis"))
    return fail(QStringLiteral("La raiz del .qgs no es <qgis>"));
  if (!document.child(QStringLiteral("minigisPrueba")))
    return fail(QStringLiteral("Se perdio el nodo desconocido al leer"));

  const QByteArray serialized = document.toXml();
  if (serialized.isEmpty())
    return fail(QStringLiteral("No se pudo serializar el arbol XML"));

  XmlNode reparsed;
  if (!XmlNode::parse(serialized, &reparsed, &error))
    return fail(QStringLiteral("El XML serializado no se puede volver a leer: %1").arg(error.message));
  if (!reparsed.child(QStringLiteral("minigisPrueba")))
    return fail(QStringLiteral("Se perdio el nodo desconocido al serializar"));
  if (!reparsed.child(QStringLiteral("projectlayers")))
    return fail(QStringLiteral("Se perdio <projectlayers> al serializar"));

  for (ZipEntry &entry : entries)
  {
    if (entry.name == projectEntry)
      entry.data = serialized;
  }

  const QString directory = QFileInfo(target).absolutePath();
  QDir().mkpath(directory);

  if (!ZipArchive::write(target, entries, &error))
    return fail(error.message);

  QVector<ZipEntry> written;
  if (!ZipArchive::read(target, &written, &error))
    return fail(error.message);
  if (written.size() != entries.size())
    return fail(QStringLiteral("El ZIP escrito tiene %1 entradas y se esperaban %2")
                  .arg(written.size())
                  .arg(entries.size()));

  QString writtenProject;
  for (const ZipEntry &entry : written)
  {
    if (entry.name == projectEntry)
      writtenProject = entry.name;
  }
  if (writtenProject != projectEntry)
    return fail(QStringLiteral("El ZIP escrito no conserva la entrada %1").arg(projectEntry));

  // Segunda parte: cargar el proyecto, cambiar el estado que guardaria la
  // interfaz (visibilidad, relleno, etiquetas, opacidad) y comprobar que se
  // escribe y se vuelve a leer.
  std::unique_ptr<QgisProject> loadedProject;
  if (!QgisProject::load(source, &loadedProject, &error))
    return fail(error.message);

  ProjectSnapshot snapshot;
  snapshot.crsEpsg = loadedProject->canvasEpsg();
  snapshot.hasExtent = loadedProject->hasExtent();
  snapshot.extent = loadedProject->extent();
  snapshot.layers = loadedProject->layers();

  for (ProjectLayer &layer : snapshot.layers)
  {
    if (layer.name == QStringLiteral("parcels"))
    {
      layer.visible = false;
      layer.style.fillColor = QColor(10, 20, 30);
      layer.style.strokeWidth = 2.0;
    }
    else if (layer.name == QStringLiteral("cities"))
    {
      layer.labels.fields = QStringList {QStringLiteral("name"), QStringLiteral("country")};
      layer.labels.fontSize = 12.0;
      layer.labels.haloEnabled = false;
      // Ajustes propios de MiniGIS: van en <customproperties>, no en <labeling>.
      layer.labels.minimumDistance = 42.0;
      layer.labels.discardDuplicates = false;
    }
    else if (layer.name == QStringLiteral("orto"))
    {
      layer.raster.opacity = 50;
      // Recorte con mas precision que la que muestra el dialogo: el proyecto
      // tiene que conservarlo (y no quedar "modificado" tras guardar).
      layer.raster.stretch = RasterStyle::Stretch::PercentClip;
      layer.raster.percentLow = 12.345678901234;
      layer.raster.percentHigh = 90.0;
    }
  }

  const QString modifiedTarget = target + QStringLiteral(".modificado.qgz");

  // Quitar una capa y anadir otra: el proyecto guardado debe reflejar el mapa.
  for (int index = snapshot.layers.size() - 1; index >= 0; --index)
  {
    if (snapshot.layers.at(index).name == QStringLiteral("parcels_categorizado"))
      snapshot.layers.removeAt(index);
  }

  ProjectLayer added;
  added.type = ProjectLayer::Type::Vector;
  added.name = QStringLiteral("parcels_utm30");
  added.provider = QStringLiteral("ogr");
  added.sourcePath = QDir::cleanPath(
    QDir(QFileInfo(source).absolutePath()).absoluteFilePath(QStringLiteral("../shapefiles/parcels_utm30.shp")));
  added.geometryKind = GeometryKind::Polygon;
  added.geometryName = QStringLiteral("MultiPolygon");
  added.crsEpsg = 25830;
  added.style = Style::defaultForKind(GeometryKind::Polygon, 1);
  // Capa nueva con etiquetas apagadas: el escritor tiene que guardar los ajustes
  // propios igualmente, y el lector recuperarlos aunque esten apagadas.
  added.labels.enabled = false;
  added.labels.minimumDistance = 33.0;
  snapshot.layers.append(added);

  if (!loadedProject->save(modifiedTarget, snapshot, &error))
    return fail(error.message);

  std::unique_ptr<QgisProject> reloaded;
  if (!QgisProject::load(modifiedTarget, &reloaded, &error))
    return fail(error.message);

  if (!reloaded->document().child(QStringLiteral("minigisPrueba")))
    return fail(QStringLiteral("El guardado de cambios perdio el nodo desconocido"));

  bool parcelsOk = false;
  bool citiesOk = false;
  bool rasterOk = false;
  bool addedOk = false;
  bool removedOk = true;
  for (const ProjectLayer &layer : reloaded->layers())
  {
    if (layer.name == QStringLiteral("parcels"))
    {
      parcelsOk = !layer.visible && layer.style.fillColor == QColor(10, 20, 30)
                  && std::abs(layer.style.strokeWidth - 2.0) < 1e-9;
    }
    else if (layer.name == QStringLiteral("cities"))
    {
      citiesOk = layer.labels.enabled && layer.labels.fields.size() == 2
                 && layer.labels.fields.at(0) == QStringLiteral("name")
                 && layer.labels.fields.at(1) == QStringLiteral("country")
                 && std::abs(layer.labels.fontSize - 12.0) < 1e-9 && !layer.labels.haloEnabled
                 && std::abs(layer.labels.minimumDistance - 42.0) < 1e-9
                 && !layer.labels.discardDuplicates;
    }
    else if (layer.name == QStringLiteral("orto"))
    {
      rasterOk = layer.raster.opacity == 50
                 && layer.raster.stretch == RasterStyle::Stretch::PercentClip
                 && std::abs(layer.raster.percentLow - 12.345678901234) < 1e-9
                 && std::abs(layer.raster.percentHigh - 90.0) < 1e-9;
    }
    else if (layer.name == QStringLiteral("parcels_utm30"))
    {
      addedOk = !layer.id.isEmpty() && !layer.labels.enabled
                && std::abs(layer.labels.minimumDistance - 33.0) < 1e-9;
    }
    else if (layer.name == QStringLiteral("parcels_categorizado"))
    {
      removedOk = false;
    }
  }

  if (!parcelsOk)
    return fail(QStringLiteral("El cambio de visibilidad/estilo de parcels no se guardo"));
  if (!citiesOk)
    return fail(QStringLiteral("El cambio de etiquetas de cities no se guardo"));
  if (!rasterOk)
    return fail(QStringLiteral("El cambio de opacidad del raster no se guardo"));
  if (!addedOk)
    return fail(QStringLiteral("La capa anadida no se guardo con id"));
  if (!removedOk)
    return fail(QStringLiteral("La capa cerrada sigue en el proyecto"));

  // La firma del raster guardado tiene que ser la misma que la del releido: si el
  // ida y vuelta de los percentiles no fuese estable, el proyecto quedaria
  // "modificado" para siempre despues de guardar.
  {
    ProjectSnapshot savedRaster;
    ProjectSnapshot reloadedRaster;
    for (const ProjectLayer &layer : snapshot.layers)
    {
      if (layer.name == QStringLiteral("orto"))
        savedRaster.layers.append(layer);
    }
    for (const ProjectLayer &layer : reloaded->layers())
    {
      if (layer.name == QStringLiteral("orto"))
        reloadedRaster.layers.append(layer);
    }
    if (savedRaster.layers.isEmpty() || reloadedRaster.layers.isEmpty())
      return fail(QStringLiteral("No se encontro la capa raster para comparar la firma"));
    if (projectSnapshotSignature(savedRaster) != projectSnapshotSignature(reloadedRaster))
      return fail(QStringLiteral("La firma del raster cambia al guardar y releer (percentiles)"));
    std::printf("[OK] la firma del raster no cambia al guardar y releer\n");
  }

  // Un segundo guardado con los ids releidos no debe duplicar la capa nueva.
  ProjectSnapshot second;
  second.crsEpsg = reloaded->canvasEpsg();
  second.hasExtent = reloaded->hasExtent();
  second.extent = reloaded->extent();
  second.layers = reloaded->layers();
  if (!reloaded->save(modifiedTarget, second, &error))
    return fail(error.message);

  std::unique_ptr<QgisProject> twice;
  if (!QgisProject::load(modifiedTarget, &twice, &error))
    return fail(error.message);
  int addedCount = 0;
  for (const ProjectLayer &layer : twice->layers())
  {
    if (layer.name == QStringLiteral("parcels_utm30"))
      ++addedCount;
  }
  if (addedCount != 1)
    return fail(QStringLiteral("El segundo guardado duplico la capa nueva (%1 copias)").arg(addedCount));

  // La firma decide si el proyecto esta "modificado". Tiene que notar TODO lo
  // que se guarda de las etiquetas: si falta un campo, cambiarlo no avisa al
  // cerrar y la edicion se pierde sin decir nada.
  {
    ProjectSnapshot base;
    ProjectLayer layer;
    layer.id = QStringLiteral("capa");
    layer.type = ProjectLayer::Type::Vector;
    layer.name = QStringLiteral("capa");
    layer.labels.enabled = true;
    layer.labels.fields = QStringList {QStringLiteral("name")};
    base.layers.append(layer);

    const QByteArray signature = projectSnapshotSignature(base);

    struct Change
    {
      const char *name;
      void (*apply)(LabelStyle &);
    };
    const Change changes[] = {
      {"separator", [](LabelStyle &s) { s.separator = QStringLiteral(" / "); }},
      {"sizeMode", [](LabelStyle &s) { s.sizeMode = LabelStyle::SizeMode::MapUnits; }},
      {"fontFamily", [](LabelStyle &s) { s.fontFamily = QStringLiteral("Arial"); }},
      {"bold", [](LabelStyle &s) { s.bold = true; }},
      {"italic", [](LabelStyle &s) { s.italic = true; }},
      {"haloEnabled", [](LabelStyle &s) { s.haloEnabled = false; }},
      {"haloColor", [](LabelStyle &s) { s.haloColor = QColor(1, 2, 3); }},
      {"placement", [](LabelStyle &s) { s.placement = LabelStyle::Placement::Line; }},
      {"maximumLabels", [](LabelStyle &s) { s.maximumLabels = 1; }},
      {"minimumFeatureSize", [](LabelStyle &s) { s.minimumFeatureSize = 0.0; }},
      {"minimumDistance", [](LabelStyle &s) { s.minimumDistance = 42.0; }},
      {"discardDuplicates", [](LabelStyle &s) { s.discardDuplicates = false; }},
    };
    for (const Change &change : changes)
    {
      ProjectSnapshot changed = base;
      change.apply(changed.layers[0].labels);
      if (projectSnapshotSignature(changed) == signature)
        return fail(QStringLiteral("La firma no nota el cambio de etiquetas «%1»")
                      .arg(QString::fromLatin1(change.name)));
    }
    std::printf("[OK] la firma detecta todos los cambios de etiquetas\n");

    // Lo mismo con el recorte de percentiles del raster.
    ProjectSnapshot rasterBase;
    ProjectLayer rasterLayer;
    rasterLayer.id = QStringLiteral("orto");
    rasterLayer.type = ProjectLayer::Type::Raster;
    rasterLayer.name = QStringLiteral("orto");
    rasterBase.layers.append(rasterLayer);
    const QByteArray rasterSignature = projectSnapshotSignature(rasterBase);
    rasterBase.layers[0].raster.percentLow = 12.5;
    if (projectSnapshotSignature(rasterBase) == rasterSignature)
      return fail(QStringLiteral("La firma no nota el cambio de recorte de percentiles"));
    std::printf("[OK] la firma detecta el cambio de recorte de percentiles\n");
  }

  // Una autoridad no EPSG (ESRI:102100) no puede convertirse en un EPSG: ese
  // numero no existe en PROJ y la capa saldria fuera de la vista sin decir por que.
  {
    QTemporaryDir directory;
    if (!directory.isValid())
      return fail(QStringLiteral("No hay carpeta temporal para la prueba de SRC ajeno"));

    const QString esriWkt = QStringLiteral(
      "PROJCS[\"WGS_84_Pseudo-Mercator\",GEOGCS[\"GCS_WGS_1984\",DATUM[\"D_WGS_1984\","
      "SPHEROID[\"WGS_1984\",6378137.0,298.257223563]],PRIMEM[\"Greenwich\",0.0],"
      "UNIT[\"Degree\",0.0174532925199433]],PROJECTION[\"Mercator_Auxiliary_Sphere\"],"
      "PARAMETER[\"False_Easting\",0.0],PARAMETER[\"False_Northing\",0.0],"
      "PARAMETER[\"Central_Meridian\",0.0],PARAMETER[\"Standard_Parallel_1\",0.0],"
      "PARAMETER[\"Auxiliary_Sphere_Type\",0.0],UNIT[\"Meter\",1.0]]");
    const auto importable = [](int epsg) {
      OGRSpatialReference srs;
      return epsg > 0 && srs.importFromEPSG(epsg) == OGRERR_NONE;
    };

    // Proyecto QGIS con projectCrs/lienzo en ESRI:102100.
    const QString srs = QStringLiteral(
      "<spatialrefsys><srid>102100</srid><authid>ESRI:102100</authid><wkt>%1</wkt></spatialrefsys>")
                          .arg(esriWkt);
    const QString projectPath = directory.filePath(QStringLiteral("ajeno.qgs"));
    QFile projectFile(projectPath);
    if (!projectFile.open(QIODevice::WriteOnly))
      return fail(QStringLiteral("No se pudo escribir el proyecto con SRC ajeno"));
    projectFile.write(QStringLiteral("<qgis><projectCrs>%1</projectCrs><mapcanvas>"
                                     "<destinationsrs>%1</destinationsrs></mapcanvas></qgis>")
                        .arg(srs).toUtf8());    projectFile.close();

    std::unique_ptr<QgisProject> project;
    if (!QgisProject::load(projectPath, &project, &error))
      return fail(QStringLiteral("No se pudo leer el proyecto con SRC ajeno: %1").arg(error.message));

    if (project->crsEpsg() == 102100 || project->canvasEpsg() == 102100)
      return fail(QStringLiteral("El codigo ESRI se uso como EPSG (%1)").arg(project->crsEpsg()));

    // El lienzo se dibuja en el SRC del proyecto: un EPSG importable, o un SRC
    // propio (id sintetico) que conserva el WKT. Nunca se cae a 4326.
    const int canvas = project->canvasEpsg();
    const bool precise = isSyntheticCrs(canvas) ? !crsDefinition(canvas).isEmpty() : importable(canvas);
    if (!precise)
      return fail(QStringLiteral("El SRC del lienzo no se puede usar: %1").arg(canvas));
    if (isSyntheticCrs(canvas) && !crsDefinition(canvas).contains(QStringLiteral("WGS_84_Pseudo-Mercator")))
      return fail(QStringLiteral("El lienzo no usa el WKT del proyecto: %1").arg(crsDefinition(canvas)));

    // Al guardar tampoco puede aparecer un EPSG inventado.
    ProjectSnapshot copy;
    copy.crsEpsg = project->canvasEpsg();
    copy.layers = project->layers();
    const QString savedPath = directory.filePath(QStringLiteral("ajeno-copia.qgs"));
    if (!project->save(savedPath, copy, &error))
      return fail(QStringLiteral("No se pudo guardar el proyecto con SRC ajeno: %1").arg(error.message));
    QFile savedFile(savedPath);
    if (!savedFile.open(QIODevice::ReadOnly))
      return fail(QStringLiteral("No se pudo releer el proyecto guardado"));
    if (QString::fromUtf8(savedFile.readAll()).contains(QStringLiteral("EPSG:102100")))
      return fail(QStringLiteral("El proyecto guardado inventa un EPSG:102100"));

    // Un .prj con autoridad ESRI tampoco puede reportarse como EPSG.
    const QString shapefileDir =
      QDir(QFileInfo(source).absolutePath()).absoluteFilePath(QStringLiteral("../shapefiles"));
    if (QFileInfo::exists(QDir(shapefileDir).absoluteFilePath(QStringLiteral("cities.shp"))))
    {
      for (const char *extension : {"shp", "shx", "dbf"})
      {
        const QString name = QStringLiteral("esri.") + QString::fromLatin1(extension);
        if (!QFile::copy(QDir(shapefileDir).absoluteFilePath(QStringLiteral("cities.") + QString::fromLatin1(extension)),
                         directory.filePath(name)))
          return fail(QStringLiteral("No se pudo copiar %1").arg(name));
      }
      QFile prj(directory.filePath(QStringLiteral("esri.prj")));
      if (!prj.open(QIODevice::WriteOnly))
        return fail(QStringLiteral("No se pudo escribir el .prj de prueba"));
      prj.write(esriWkt.toUtf8());
      prj.close();

      Error layerError;
      const std::shared_ptr<VectorLayer> layer =
        VectorLayer::open(directory.filePath(QStringLiteral("esri.shp")), &layerError);
      if (!layer)
        return fail(QStringLiteral("No se pudo abrir el shapefile con SRC ESRI: %1").arg(layerError.message));
      if (layer->crsEpsg() == 102100 || layer->crsDescription().contains(QStringLiteral("EPSG:102100")))
        return fail(QStringLiteral("El .prj con autoridad ESRI se reporta como EPSG:102100"));
    }

    // El resolutor comun (lo usan vectores y raster): con una autoridad ESRI en el
    // propio SRS no puede devolver ese numero como EPSG.
    QString esriAuthorised = esriWkt;
    esriAuthorised.chop(1);
    esriAuthorised += QStringLiteral(",AUTHORITY[\"ESRI\",\"102100\"]]");
    OGRSpatialReference esriSrs;
    if (esriSrs.SetFromUserInput(esriAuthorised.toUtf8().constData()) == OGRERR_NONE)
    {
      const char *rawCode = esriSrs.GetAuthorityCode(nullptr);
      const char *rawName = esriSrs.GetAuthorityName(nullptr);
      const bool carriesEsriCode =
        rawCode && rawName && QString::fromLatin1(rawCode) == QStringLiteral("102100")
        && QString::fromLatin1(rawName).compare(QStringLiteral("ESRI"), Qt::CaseInsensitive) == 0;
      if (carriesEsriCode)
      {
        if (epsgCodeOf(esriSrs) == 102100)
          return fail(QStringLiteral("epsgCodeOf acepta un codigo ESRI como EPSG"));
        std::printf("[OK] epsgCodeOf no acepta un codigo ESRI como EPSG\n");
      }
    }

    // La clave de cache de un SRC sale de su DEFINICION, no del id de sesion:
    // dos SRC propios distintos no comparten clave, la misma da siempre la
    // misma, y sin definicion no hay clave.
    QString otherWkt = esriWkt;
    otherWkt.replace(QStringLiteral("\"Central_Meridian\",0.0"),
                     QStringLiteral("\"Central_Meridian\",3.0"));
    if (otherWkt == esriWkt)
      return fail(QStringLiteral("La prueba de claves de SRC no cambio el WKT"));
    if (crsCacheKey(esriWkt).isEmpty() || crsCacheKey(esriWkt) == crsCacheKey(QStringLiteral("EPSG:4326"))
        || crsCacheKey(esriWkt) == crsCacheKey(otherWkt) || !crsCacheKey(QString()).isEmpty())
      return fail(QStringLiteral("La clave de cache del SRC no distingue definiciones"));
    if (crsCacheKey(esriWkt) != crsCacheKey(QStringLiteral(" ") + esriWkt + QStringLiteral(" ")))
      return fail(QStringLiteral("La clave de cache del SRC no es estable para la misma definicion"));

    std::printf("[OK] SRC con autoridad no EPSG: no se inventa un codigo EPSG\n");
  }

  // Save-As a otra carpeta: la ruta se reescribe, pero las claves del datasource
  // (`|layername=`, `|geometrytype=`...) tienen que sobrevivir. Sin ellas el
  // proyecto reabre la primera capa del archivo en vez de la que declara.
  {
    QTemporaryDir origin;
    QTemporaryDir destination;
    if (!origin.isValid() || !destination.isValid())
      return fail(QStringLiteral("No hay carpeta temporal para la prueba de Save As"));

    // Un `|` en el nombre del archivo (legal en Linux) no puede cortar la ruta:
    // las claves empiezan en `|layername=`, no en el primer `|`.
    const ProjectDatasource piped =
      parseProjectDatasource(QStringLiteral("../datos/ca|pa.gpkg|layername=parcels"), origin.path());
    if (!piped.valid || !piped.absolutePath.endsWith(QStringLiteral("datos/ca|pa.gpkg")))
      return fail(QStringLiteral("La ruta con «|» se corto: %1").arg(piped.absolutePath));
    if (piped.layerName != QStringLiteral("parcels")
        || piped.suffix != QStringLiteral("|layername=parcels"))
      return fail(QStringLiteral("Las claves del datasource con «|» se perdieron: %1").arg(piped.suffix));

    const QString projectPath = origin.filePath(QStringLiteral("proyecto.qgs"));
    QFile projectFile(projectPath);
    if (!projectFile.open(QIODevice::WriteOnly))
      return fail(QStringLiteral("No se pudo escribir el proyecto de prueba"));
    projectFile.write(QStringLiteral(
      "<qgis><projectlayers><maplayer type=\"vector\">"
      "<id>capa_gpkg</id>"
      "<datasource>../datos/ejemplo.gpkg|layername=parcels|geometrytype=MultiPolygon</datasource>"
      "<layername>parcels</layername><provider>ogr</provider>"
      "</maplayer></projectlayers>"
      "<layer-tree-group><layer-tree-layer id=\"capa_gpkg\" source=\"\"/></layer-tree-group>"
      "</qgis>").toUtf8());
    projectFile.close();

    std::unique_ptr<QgisProject> project;
    if (!QgisProject::load(projectPath, &project, &error))
      return fail(QStringLiteral("No se pudo leer el proyecto de prueba: %1").arg(error.message));

    const QString savedPath = destination.filePath(QStringLiteral("copia/proyecto.qgs"));
    QDir().mkpath(QFileInfo(savedPath).absolutePath());

    ProjectSnapshot copy;
    copy.crsEpsg = project->canvasEpsg();
    copy.layers = project->layers();
    if (!project->save(savedPath, copy, &error))
      return fail(QStringLiteral("No se pudo guardar la copia del proyecto: %1").arg(error.message));

    std::unique_ptr<QgisProject> copyReloaded;
    if (!QgisProject::load(savedPath, &copyReloaded, &error))
      return fail(QStringLiteral("No se pudo releer la copia: %1").arg(error.message));

    const XmlNode *layers = copyReloaded->document().child(QStringLiteral("projectlayers"));
    const XmlNode *maplayer = layers ? layers->child(QStringLiteral("maplayer")) : nullptr;
    const XmlNode *datasource = maplayer ? maplayer->child(QStringLiteral("datasource")) : nullptr;
    if (!datasource)
      return fail(QStringLiteral("La copia no conserva el <datasource> de la capa"));
    if (!datasource->text().endsWith(
          QStringLiteral("ejemplo.gpkg|layername=parcels|geometrytype=MultiPolygon")))
      return fail(QStringLiteral("Save As perdio las claves del datasource: %1").arg(datasource->text()));
    if (datasource->text().startsWith(QStringLiteral("../datos/")))
      return fail(QStringLiteral("Save As no reescribio la ruta del datasource: %1").arg(datasource->text()));

    std::printf("[OK] Save As conserva las claves del datasource\n");
  }

  // Proyecto con SRC local sin codigo EPSG: el encuadre debe sobrevivir a la
  // ida y vuelta, no convertirse en un punto ni perderse.
  const QString localProject = QDir(QFileInfo(source).absolutePath())
                                 .absoluteFilePath(QStringLiteral("qgis_local.qgz"));
  if (QFileInfo::exists(localProject))
  {
    std::unique_ptr<QgisProject> local;
    if (!QgisProject::load(localProject, &local, &error))
      return fail(QStringLiteral("No se pudo leer el proyecto con SRC local: %1").arg(error.message));
    if (local->crsEpsg() != 0 || !isSyntheticCrs(local->canvasEpsg()))
      return fail(QStringLiteral("El SRC local no se detecto como propio (crs=%1 canvas=%2)")
                    .arg(local->crsEpsg())
                    .arg(local->canvasEpsg()));
    // El encuadre esta en el SRC del lienzo (metros), no convertido a grados.
    if (!local->hasExtent() || local->extent().width() < 1000.0 || local->extent().height() < 1000.0)
      return fail(QStringLiteral("El encuadre del SRC local no esta en sus unidades (metros)"));

    ProjectSnapshot localSnapshot;
    localSnapshot.crsEpsg = local->canvasEpsg();
    localSnapshot.hasExtent = local->hasExtent();
    localSnapshot.extent = local->extent();
    localSnapshot.layers = local->layers();

    const QString localTarget = target + QStringLiteral(".local.qgz");
    if (!local->save(localTarget, localSnapshot, &error))
      return fail(QStringLiteral("No se pudo guardar el proyecto con SRC local: %1").arg(error.message));

    std::unique_ptr<QgisProject> localReloaded;
    if (!QgisProject::load(localTarget, &localReloaded, &error))
      return fail(QStringLiteral("No se pudo releer el proyecto con SRC local: %1").arg(error.message));
    if (!localReloaded->hasExtent() || localReloaded->extent().width() < 1000.0)
      return fail(QStringLiteral("El encuadre del SRC local se perdio al guardar"));
    if (std::abs(localReloaded->extent().width() - local->extent().width()) > local->extent().width() * 0.01)
      return fail(QStringLiteral("El encuadre del SRC local cambio demasiado al guardar (%1 -> %2)")
                    .arg(local->extent().width(), 0, 'g', 10)
                    .arg(localReloaded->extent().width(), 0, 'g', 10));

    // Mover la vista (como al hacer zoom) y guardar: el encuadre debe quedar en
    // el SRC local y volver a mostrarse aproximadamente igual al reabrir.
    ProjectSnapshot moved;
    moved.crsEpsg = local->canvasEpsg();
    moved.hasExtent = true;
    const Rectangle original = local->extent();
    moved.extent = Rectangle(original.centerX() - original.width() / 4.0,
                             original.centerY() - original.height() / 4.0,
                             original.centerX() + original.width() / 4.0,
                             original.centerY() + original.height() / 4.0);
    moved.layers = local->layers();

    if (!local->save(localTarget, moved, &error))
      return fail(QStringLiteral("No se pudo guardar el proyecto local con otra vista: %1").arg(error.message));

    std::unique_ptr<QgisProject> movedReloaded;
    if (!QgisProject::load(localTarget, &movedReloaded, &error))
      return fail(QStringLiteral("No se pudo releer el proyecto local movido: %1").arg(error.message));
    if (!movedReloaded->hasExtent()
        || std::abs(movedReloaded->extent().width() - moved.extent.width()) > moved.extent.width() * 0.02)
      return fail(QStringLiteral("El encuadre local movido no se conservo (%1 -> %2)")
                    .arg(moved.extent.width(), 0, 'g', 10)
                    .arg(movedReloaded->extent().width(), 0, 'g', 10));

    std::printf("[OK] SRC local: encuadre conservado al guardar y al mover la vista\n");
  }

  std::printf("[OK] cambios guardados y releidos: %s\n", qPrintable(modifiedTarget));
  return 0;
}
