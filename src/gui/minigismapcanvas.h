#pragma once

#include <QImage>
#include <QPointF>
#include <QSize>
#include <QWidget>

#include <memory>
#include <vector>

#include "minigisfastrenderer.h"
#include "minigisgridrenderer.h"
#include "minigislabelrenderer.h"
#include "minigismaprenderer.h"
#include "minigisrasterrenderer.h"
#include "minigisrectangle.h"

namespace minigis
{

class RasterLayer;
class RasterMosaic;
class VectorLayer;

/**
 * Lienzo de mapa (equivalente simplificado a QgsMapCanvas).
 *
 * Responsabilidades:
 *   * mantener la lista de capas y la capa activa
 *   * gestionar la extension visible (zoom con la rueda, paneo arrastrando)
 *   * pedir el renderizado a MapRenderer y pintarlo
 */
class MapCanvas : public QWidget
{
  Q_OBJECT

public:
  /**
   * Motor de dibujo del lienzo.
   *
   *   * `Legacy`: lectura directa de la capa con OGR en cada cuadro (el
   *     comportamiento historico; se conserva para poder comparar y como red de
   *     seguridad).
   *   * `Fast`: usa el GeometryStore de cada capa (R-tree + simplificacion +
   *     dibujado por lotes). Las capas que aun no tienen almacen se dibujan con
   *     el camino clasico, respetando el orden de apilado.
   *   * `Auto`: `Fast` en cuanto alguna capa tiene almacen; si no, `Legacy`.
   */
  enum class RendererBackend
  {
    Auto,
    Legacy,
    Fast
  };

  /**
   * Entrada de la banda raster: una capa suelta o un mosaico. El orden del
   * vector es el de apilado (primera entrada, fondo del mapa).
   */
  struct RasterStackEntry
  {
    std::shared_ptr<RasterLayer> layer;
    std::shared_ptr<RasterMosaic> mosaic;
  };

  explicit MapCanvas(QWidget *parent = nullptr);
  ~MapCanvas() override;

  std::shared_ptr<VectorLayer> addLayer(const std::shared_ptr<VectorLayer> &layer, bool zoomToExtent = false,
                                        bool allowDuplicate = false);
  bool removeLayer(const std::shared_ptr<VectorLayer> &layer);
  void clearLayers();
  const std::vector<std::shared_ptr<VectorLayer>> &layers() const { return mLayers; }
  bool contains(const std::shared_ptr<VectorLayer> &layer) const;

  /**
   * Capas raster. Se dibujan siempre debajo de las vectoriales y en su propio
   * orden de carga; el panel las presenta en esa misma semantica (primera fila,
   * fondo del mapa).
   */
  std::shared_ptr<RasterLayer> addRasterLayer(const std::shared_ptr<RasterLayer> &layer,
                                              bool zoomToExtent = false, bool allowDuplicate = false);
  bool removeRasterLayer(const std::shared_ptr<RasterLayer> &layer);
  void clearRasterLayers();
  const std::vector<std::shared_ptr<RasterLayer>> &rasterLayers() const { return mRasterLayers; }
  bool containsRaster(const std::shared_ptr<RasterLayer> &layer) const;

  /**
   * Mosaicos raster. Comparten la banda de dibujado con las capas sueltas (van
   * debajo de las vectoriales) y se apilan en el orden en que se cargaron, unos
   * respecto de otros y respecto de los rasters sueltos.
   */
  std::shared_ptr<RasterMosaic> addMosaic(const std::shared_ptr<RasterMosaic> &mosaic,
                                          bool zoomToExtent = false);
  bool removeMosaic(const std::shared_ptr<RasterMosaic> &mosaic);
  const std::vector<std::shared_ptr<RasterMosaic>> &mosaics() const { return mMosaics; }
  bool containsMosaic(const std::shared_ptr<RasterMosaic> &mosaic) const;

  /** Banda raster completa (capas sueltas y mosaicos) en orden de apilado. */
  const std::vector<RasterStackEntry> &rasterStack() const { return mRasterStack; }

  /**
   * Maximo de hojas de mosaico que se leen por cuadro (0 = sin limite). Mientras
   * se carga una cobertura se dibuja un subconjunto: un cuadro de pais con 508
   * hojas tardaria decenas de segundos y congelaria la ventana.
   */
  void setRasterTileBudget(int budget);
  int rasterTileBudget() const { return mRasterTileBudget; }

  /**
   * Una hoja entro o salio del mosaico (o cambio su estado): el cuadro cacheado
   * ya no vale. No encuadra: durante una carga el encuadre se hace al final.
   */
  void mosaicChanged(const std::shared_ptr<RasterMosaic> &mosaic);

  /** Estadisticas del ultimo cuadro raster (bytes leidos, pixeles pintados). */
  const RasterRenderer::FrameStats &rasterFrameStats() const { return mRasterRenderer.lastStats(); }

  std::shared_ptr<VectorLayer> currentLayer() const { return mCurrentLayer; }
  void setCurrentLayer(const std::shared_ptr<VectorLayer> &layer);

  Rectangle extent() const { return mExtent; }
  void setExtent(const Rectangle &extent);

  void zoomToFullExtent();
  void zoomToLayer(const std::shared_ptr<VectorLayer> &layer);
  void zoomToLayer(const std::shared_ptr<RasterLayer> &layer);
  void zoomToLayer(const std::shared_ptr<RasterMosaic> &mosaic);

  /**
   * Encuadra una extension concreta con el mismo ajuste (aspecto, tamano minimo y
   * margen) que zoomToFullExtent. Lo usan las cargas que anaden varias capas a la
   * vez: encuadrar solo la primera dejaria las demas fuera de la vista.
   */
  void zoomToExtent(const Rectangle &extent);

  void zoomIn();
  void zoomOut();
  void zoomBy(double factor, const QPointF &anchorPixel = QPointF());

  double mapUnitsPerPixel() const;

  int destinationEpsg() const { return mDestinationEpsg; }
  void setDestinationEpsg(int epsg);

  /** Limite de elementos dibujados por capa (0 = sin limite). */
  void setMaximumFeaturesPerLayer(qint64 maximum)
  {
    mMaximumFeatures = maximum;
    invalidateFrameCache();
  }
  qint64 maximumFeaturesPerLayer() const { return mMaximumFeatures; }

  void setRendererBackend(RendererBackend backend);
  RendererBackend rendererBackend() const { return mBackend; }

  /** Vertices maximos por cuadro en el camino acelerado (0 = sin limite). */
  void setVertexBudget(qint64 budget)
  {
    mFastOptions.vertexBudget = budget;
    invalidateFrameCache();
  }
  qint64 vertexBudget() const { return mFastOptions.vertexBudget; }

  /**
   * Elementos cuya geometria se lee del archivo por cuadro cuando la capa esta
   * indexada por envolventes (capas que no caben en memoria). 0 = sin limite.
   */
  void setReadBudget(qint64 budget)
  {
    mFastOptions.readBudget = budget;
    invalidateFrameCache();
  }
  qint64 readBudget() const { return mFastOptions.readBudget; }

  /**
   * Filtra en origen con el indice espacial del archivo. Solo afecta a las capas
   * que se dibujan con el camino clasico (las que no caben en el almacen).
   */
  void setUseSpatialFilter(bool enabled)
  {
    mRenderer.setUseSpatialFilter(enabled);
    invalidateFrameCache();
    update();
  }
  bool useSpatialFilter() const { return mRenderer.useSpatialFilter(); }

  /**
   * Modo borrador: se activa mientras se arrastra o se hace zoom y se desactiva
   * al parar. Sin suavizado, con simplificacion mas agresiva y a media
   * resolucion; el cuadro final se pide al terminar la interaccion.
   */
  void setDraftMode(bool draft);
  bool draftMode() const { return mDraftMode; }

  /** Estadisticas del ultimo cuadro acelerado (elementos y vertices dibujados). */
  const FastMapRenderer::FrameStats &fastFrameStats() const { return mFastRenderer.lastStats(); }

  /** Estadisticas del ultimo etiquetado (etiquetas colocadas y descartadas). */
  const LabelRenderer::FrameStats &labelFrameStats() const { return mLabelRenderer.lastStats(); }

  /** Interruptor global de etiquetas: apaga las de todas las capas de golpe. */
  void setLabelsVisible(bool visible);

  /** Dibuja las etiquetas sobre un cuadro ya renderizado (siempre, no solo la franja). */
  void drawLabels(QImage &image, const MapToPixel &transform, const QSize &size, bool draft);
  bool labelsVisible() const { return mLabelsVisible; }

  /**
   * Grilla de referencia dibujada encima del mapa y debajo de las etiquetas.
   * No se guarda en la cache del cuadro: cambiar el estilo repinta, pero el
   * paneo sigue reutilizando la geometria.
   */
  void setGridStyle(const GridStyle &style);
  const GridStyle &gridStyle() const { return mGridStyle; }

  /** Lineas que dibujo el ultimo cuadro (lo usa --check-grid). */
  const GridRenderer::FrameStats &gridFrameStats() const { return mGridRenderer.lastStats(); }

  /** Milisegundos del ultimo cuadro que reutilizo el anterior (0 si no lo hizo). */
  qint64 lastReuseMilliseconds() const { return mLastReuseMs; }

  /**
   * Redibuja el mapa descartando el cuadro cacheado. Se llama cuando cambia algo
   * que afecta al dibujado (simbologia, visibilidad, opciones del motor). El
   * lienzo ya detecta por si mismo esos cambios (revision de las capas), pero
   * invalidadar aqui hace el redibujado inmediato y deja clara la intencion.
   */
  void refreshMap();

  /**
   * Imagen del estado actual; la usa el modo --snapshot, el banco de pruebas y
   * el propio paintEvent. Con `draft` se pide el cuadro de baja calidad que se
   * usa durante las interacciones.
   */
  QImage renderToImage(const QSize &size, bool draft = false);

  /** Milisegundos que tardo el ultimo render (se muestra en la barra de estado). */
  qint64 lastRenderMilliseconds() const { return mLastRenderMs; }

  /**
   * True si el ultimo cuadro reutilizo el anterior en lugar de redibujar la
   * geometria. Es el invariante que comprueba que Identificar (o cualquier
   * overlay) no invalida la cache; los milisegundos no sirven para eso porque
   * reutilizar puede tardar 0 ms.
   */
  bool lastFrameReused() const { return mLastFrameReused; }

  /**
   * Marca el punto del ultimo clic de Identificar, en coordenadas de mapa. La
   * cruz se dibuja encima del cuadro cacheado: no invalida la cache ni obliga a
   * redibujar la geometria.
   */
  void setIdentifyMarker(const QPointF &mapPoint);
  void clearIdentifyMarker();
  bool hasIdentifyMarker() const { return mHasIdentifyMarker; }

  /**
   * Selecciona un elemento vectorial y prepara su resalte. El trazado se
   * construye una vez (nivel 0) y se dibuja como overlay sobre el cuadro
   * cacheado; no toca la revision de la capa ni invalida la cache. Si no se
   * puede obtener la geometria, la seleccion queda vacia.
   */
  void setSelectedFeature(const std::shared_ptr<VectorLayer> &layer, qint64 fid);
  void clearSelectedFeature();
  bool hasSelectedFeature() const { return mSelectionLayer != nullptr && mSelectionFid >= 0; }
  qint64 selectedFeatureId() const { return mSelectionFid; }
  std::shared_ptr<VectorLayer> selectedFeatureLayer() const { return mSelectionLayer; }

  /** Extension combinada de las capas visibles. */
  Rectangle layersExtent() const;

signals:
  void layersChanged();
  void currentLayerChanged();
  void cursorMoved(const QPointF &mapPoint, bool hasCrs);
  void cursorLeft();
  void extentChanged(const Rectangle &extent);
  void scaleChanged(double mapUnitsPerPixel);
  void filesDropped(const QStringList &paths);
  void statusMessage(const QString &message, int timeoutMs);

  /**
   * Un clic izquierdo sin arrastre (desplazamiento maximo <= 3 px). El punto
   * viene del mismo MapToPixel que el dibujado, asi que es lo que hay bajo el
   * cursor.
   */
  void identifyRequested(const QPointF &mapPoint, const QPoint &pixel);

protected:
  void paintEvent(QPaintEvent *event) override;
  void resizeEvent(QResizeEvent *event) override;
  void wheelEvent(QWheelEvent *event) override;
  void mousePressEvent(QMouseEvent *event) override;
  void mouseMoveEvent(QMouseEvent *event) override;
  void mouseReleaseEvent(QMouseEvent *event) override;
  void mouseDoubleClickEvent(QMouseEvent *event) override;
  void keyPressEvent(QKeyEvent *event) override;
  void leaveEvent(QEvent *event) override;
  void dragEnterEvent(QDragEnterEvent *event) override;
  void dragMoveEvent(QDragMoveEvent *event) override;
  void dropEvent(QDropEvent *event) override;

private:
  void updateCursorShape();
  Rectangle adjustedExtent(const Rectangle &target) const;
  void paintEmptyState(QPainter &painter) const;

  /** Activa el modo borrador y reinicia la cuenta para el cuadro de calidad. */
  void beginInteraction();

  /** Ajusta la extension a la rejilla de pixeles: evita costuras al reutilizar. */
  Rectangle snappedExtent(const Rectangle &extent) const;

  /**
   * Intenta reutilizar el cuadro anterior del mismo nivel de calidad cuando el
   * cambio de extension es solo un desplazamiento de un numero entero de pixeles
   * a la misma escala: copia la imagen anterior y deja en `exposed` la zona que
   * hay que volver a dibujar.
   */
  bool reusePreviousFrame(QImage &image, const QSize &size, bool draft, QRegion &exposed);

  /** Invalida las caches de cuadro (cambio de capas, de SRC o de tamano). */
  void invalidateFrameCache();

  /**
   * Dibuja la cruz del ultimo clic sobre un cuadro ya renderizado. Se llama
   * despues de guardar la cache, igual que las etiquetas, para que el cuadro
   * cacheado quede limpio y el marcador no obligue a redibujar.
   */
  void drawIdentifyMarker(QImage &image, const MapToPixel &transform) const;

  /**
   * Dibuja el contorno del elemento seleccionado (halo oscuro + amarillo) sobre
   * el cuadro ya renderizado, despues de las etiquetas y antes del marcador.
   */
  void drawSelection(QImage &image, const MapToPixel &transform) const;

  /** Dibuja la grilla sobre un cuadro ya renderizado (antes de las etiquetas). */
  void drawGrid(QImage &image, const QSize &size);

  /** Construye el trazado del elemento; false si no hay geometria disponible. */
  bool buildSelectionPath(const std::shared_ptr<VectorLayer> &layer, qint64 fid);

  std::vector<std::shared_ptr<VectorLayer>> mLayers;
  std::vector<std::shared_ptr<RasterLayer>> mRasterLayers;
  std::vector<std::shared_ptr<RasterMosaic>> mMosaics;
  /** Orden de dibujado de la banda raster (capas sueltas y mosaicos mezclados). */
  std::vector<RasterStackEntry> mRasterStack;
  std::shared_ptr<VectorLayer> mCurrentLayer;
  MapRenderer mRenderer;
  FastMapRenderer mFastRenderer;
  RasterRenderer mRasterRenderer;
  LabelRenderer mLabelRenderer;
  GridRenderer mGridRenderer;
  GridStyle mGridStyle;
  FastMapRenderer::Options mFastOptions;
  bool mLabelsVisible = true;
  QTimer *mQualityTimer = nullptr;
  RendererBackend mBackend = RendererBackend::Auto;
  Rectangle mExtent;
  Rectangle mDragStartExtent;
  QSize mLastSize;
  QPointF mDragOrigin;
  bool mPanning = false;
  /** Punto del press: distingue clic (<= 3 px) de arrastre. */
  QPointF mPressPosition;
  bool mPressWasDrag = false;
  QPointF mIdentifyMarker;
  bool mHasIdentifyMarker = false;
  /** Elemento seleccionado y su trazado, en coordenadas de mapa. */
  std::shared_ptr<VectorLayer> mSelectionLayer;
  qint64 mSelectionFid = -1;
  QPainterPath mSelectionPath;
  GeometryKind mSelectionKind = GeometryKind::Unknown;
  QPointF mSelectionPoint;
  bool mSelectionHasPoint = false;
  bool mDraftMode = false;
  int mDestinationEpsg = 4326;
  qint64 mMaximumFeatures = 0;
  int mRasterTileBudget = 0;
  qint64 mLastRenderMs = 0;

  // Cache del ultimo cuadro de cada nivel de calidad, para reutilizarlo al
  // desplazar el mapa. Se guardan dos (calidad y borrador) porque durante un
  // arrastre se encadenan cuadros de borrador y, al soltar, uno de calidad: si
  // solo hubiera una entrada, cada cambio de nivel la invalidaria.
  struct FrameCache
  {
    QImage image;
    Rectangle extent;
    QSize size;
    int epsg = 0;
    /** Revision del estado de las capas cuando se dibujo este cuadro. */
    quint64 revision = 0;
    /**
     * True si el cuadro se dibujo con decisiones que dependen del encuadre exacto
     * (muestreo de puntos o de envolventes). Un cuadro asi NO se puede reutilizar
     * desplazandolo: la parte copiada y la nueva franja tendrian elementos
     * distintos, y el mapa se veria incompleto o con densidad desigual.
     */
    bool viewDependent = false;
    bool valid = false;
  };

  /**
   * Numero que resume todo lo que afecta al dibujado: las opciones del motor y el
   * estado (simbologia, visibilidad) de cada capa. Forma parte de la clave de la
   * cache de cuadro, de modo que cualquier cambio obliga a redibujar.
   */
  quint64 contentRevision() const;

  FrameCache mFrameCaches[2]; // [0] calidad, [1] borrador
  quint64 mOptionsRevision = 1;
  qint64 mLastReuseMs = 0;
  bool mLastFrameReused = false;
};

} // namespace minigis
