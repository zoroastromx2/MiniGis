#pragma once

#include "minigisidentifypanel.h"
#include "minigislayerpanel.h"

#include <QMainWindow>
#include <QByteArray>
#include <QHash>
#include <QPoint>
#include <QPointF>
#include <QStringList>

#include <memory>
#include <vector>

class QAction;
class QDockWidget;
class QLabel;
class QMenu;
class QProgressBar;
class QTableView;
class QTimer;
class QToolButton;

namespace minigis
{

struct Error;
struct LayerEntry;
struct MosaicReplicaState;
class AttributeTableModel;
class GridPanel;
class IdentifyPanel;
class LayerPanel;
class LoadProgressDialog;
class MapCanvas;
class MosaicLoader;
class MosaicReplicaJob;
class QgisProject;
class RasterLayer;
class RasterMosaic;
class Rectangle;
class VectorLayer;
class VectorLayerLoader;
struct ProjectLayer;
struct ProjectSnapshot;

/**
 * Ventana principal (equivalente simplificado a QgisApp).
 *
 * Reune el lienzo, el panel de capas, la tabla de atributos y las acciones de
 * menu/barra de herramientas. Toda la logica de datos vive en minigis_core.
 */
class MainWindow : public QMainWindow
{
  Q_OBJECT

public:
  /**
   * @param restoreSettings  si es false, la ventana no lee ni escribe QSettings
   *        (se usa en las capturas de --snapshot-window para que el tamano sea
   *        el pedido y no se altere la configuracion del usuario)
   */
  explicit MainWindow(QWidget *parent = nullptr, bool restoreSettings = true);
  ~MainWindow() override;

  MapCanvas *canvas() const { return mCanvas; }

  /** Abre un archivo y anade todas sus capas al lienzo; muestra un dialogo si falla. */
  bool openLayer(const QString &path, bool zoomToExtent = false);

  /**
   * Abre un proyecto de QGIS: reconstruye capas, orden, visibilidad, SRC,
   * extension, simbologia, etiquetas y estilo raster. Sustituye el mapa actual.
   */
  bool openProject(const QString &path);

  /** Ruta del proyecto abierto; vacia si no hay ninguno. */
  QString projectPath() const { return mProjectPath; }

  /** Capas declaradas en el proyecto que no se pudieron abrir (nombre: motivo). */
  QStringList unavailableProjectLayers() const { return mUnavailableProjectLayers; }

  /** Capas abribles del proyecto (sin contar las no disponibles). */
  int projectLayerCount() const;

  bool hasProject() const;

  /** True si el mapa difiere del estado abierto/guardado del proyecto. */
  bool isProjectModified() const;

  /**
   * Abre varios archivos (linea de comandos o arrastrar y soltar); de cada uno se
   * cargan todas sus capas. Devuelve cuantos archivos se encolaron.
   */
  int loadPaths(const QStringList &paths);

  /** True mientras haya una carga en segundo plano en curso. */
  bool isLoading() const;

  /**
   * Espera a que termine la carga en curso procesando eventos (bucle de eventos
   * anidado, no una espera bloqueante): los modos de captura lo usan para
   * trabajar con el mismo camino asincrono que la aplicacion real.
   */
  bool waitForLoading(int timeoutMs = 600000);

  void showAttributeTable(bool visible);

  /**
   * Filas del panel de capas tal como las ve el usuario. La usa el modo
   * `--check-layers` para comprobar, sin ventana, que un archivo con varias
   * capas se muestra entero y agrupado bajo su nombre.
   */
  std::vector<LayerPanel::TreeRow> layerTreeRows() const;

  /**
   * Ejecuta Identificar en un punto del mapa con el alcance que dicta el arbol
   * (capa seleccionada o todas las visibles) y muestra el resultado en el dock.
   * Es el mismo camino que usa el clic del lienzo.
   */
  IdentifyResult identifyAtMapPoint(const QPointF &mapPoint);

  /**
   * Selecciona una capa por nombre, como si se hubiera pulsado en el arbol.
   * Un nombre vacio quita la seleccion. La usan el arbol de capas y el modo
   * `--check-identify` para simular la seleccion.
   */
  bool selectLayer(const QString &name);

  /** True si el dock de Identificar esta visible. */
  bool identifyPanelVisible() const;

  /** Filas del panel de Identificar, para el contrato sin ventana. */
  std::vector<IdentifyPanel::Row> identifyRows() const;
  QString identifyHeaderText() const;

  /** Amplia (o restringe) la consulta a todas las capas visibles. */
  void setSearchAllLayers(bool all);
  bool searchAllLayers() const { return mSearchAllLayers; }

  /** Elemento seleccionado (el primero del ultimo Identificar). */
  QString selectedLayerName() const;
  qint64 selectedFeatureId() const;
  bool hasSelectedFeature() const;

  /** Capa y fila que muestra la tabla de atributos (contrato sin ventana). */
  QString attributeTableLayerName() const;
  int attributeTableCurrentRow() const;

protected:
  void closeEvent(QCloseEvent *event) override;

private slots:
  void openLayerDialog();
  /** Abre el dialogo de conexion PostGIS y carga las tablas elegidas. */
  void openPostgisDialog();
  void openProjectDialog();
  void saveProject();
  void saveProjectAs();
  void openRecentLayer();
  void loadSampleData();
  void closeCurrentLayer();
  void closeAllLayers();
  void zoomToCurrentLayer();
  void editCurrentLayerStyle();
  /** Configura el contraste/bandas de la capa raster actual. */
  void editCurrentRasterStyle();
  /** Configura las etiquetas de la capa actual (campos, fuente, halo, escala). */
  void editCurrentLayerLabels();
  void showAboutDialog();
  void showSystemInfo();

  void onLayersChanged();
  void onCurrentLayerChanged();
  void onLayerPanelCurrentChanged(const LayerEntry &entry);
  void onLayerVisibilityChanged(const LayerEntry &entry, bool visible);
  void onCursorMoved(const QPointF &mapPoint, bool hasCrs);
  void onCursorLeft();
  void onScaleChanged(double mapUnitsPerPixel);
  void onStatusMessage(const QString &message, int timeoutMs);

  /** Un clic sin arrastre sobre el lienzo. */
  void onIdentifyRequested(const QPointF &mapPoint, const QPoint &pixel);
  /** Muestra u oculta el dock de resultados (menu y atajo). */
  void showIdentifyPanel(bool visible);
  void onSearchAllLayersChanged(bool all);

  // Carga en segundo plano.
  void onLoadProgress(int percent, const QString &message);
  void onLayerLoaded(const std::shared_ptr<VectorLayer> &layer, bool first);
  void onLayerLoadFailed(const QString &path, const QString &message, const QString &hint);
  void onLoadFinished(int loaded, int failed, bool cancelled);
  void onProjectLayerReady(const std::shared_ptr<VectorLayer> &layer, int requestId);
  void onProjectLayerFailed(int requestId, const QString &message, const QString &hint);

private:
  void createActions();
  void createMenusAndToolBar();
  void createDocks();
  void createStatusBar();

  void readSettings();
  void writeSettings();

  void syncLayerPanel();
  void replaceAttributeModel();
  void updateWindowTitle();
  void updateCrsLabel();
  void updateRecentFilesMenu();
  void addRecentFile(const QString &path);

  /** Abre una lista de rutas: los proyectos primero y despues las capas. */
  void openDroppedPaths(const QStringList &paths);

  /** Termina la apertura del proyecto (extension, SRC, avisos y titulo). */
  void finishProjectLoad();

  /** Entrada de proyecto por id (para aplicar estilos al llegar la capa). */
  const ProjectLayer *projectLayerById(const QString &id) const;

  /** Aviso con las capas del proyecto que no se pudieron abrir. */
  void showUnavailableProjectLayers();

  /** Capas PostGIS abiertas en la sesion (no se guardan en el .qgz). */
  int postgisLayerCount() const;

  /** Avisa, al guardar, de las capas PostGIS que quedan fuera del proyecto. */
  void warnSkippedPostgisLayers();

  /** Foto del estado actual del mapa para guardar y para la firma. */
  ProjectSnapshot buildProjectSnapshot() const;

  /**
   * Tras guardar, relee el proyecto para conocer los ids de las capas nuevas y
   * que un segundo guardado actualice en vez de duplicar.
   */
  void reloadProjectMetadata();

  /**
   * Si hay cambios sin guardar, pregunta Guardar / Descartar / Cancelar.
   * Devuelve false solo si el usuario cancela o el guardado falla.
   */
  bool maybeSaveProject();

  std::shared_ptr<VectorLayer> currentLayer() const;
  std::shared_ptr<RasterLayer> currentRaster() const { return mCurrentRaster; }
  void showError(const QString &title, const Error &error);

  /** Aplica (o limpia) la seleccion del objeto identificado. */
  void applySelection(const std::shared_ptr<VectorLayer> &layer, qint64 fid);
  void clearSelection();

  /** Pone la tabla en una capa concreta (sin tocar la seleccion del arbol). */
  void setAttributeLayer(const std::shared_ptr<VectorLayer> &layer);

  /**
   * Mueve la tabla al registro `fid`: cambia de capa si hace falta, selecciona la
   * fila y la centra. Solo se llama con la tabla visible. No le da el foco.
   */
  void showAttributeSelection(const std::shared_ptr<VectorLayer> &layer, qint64 fid);

  /** Abre un raster ya detectado y lo añade al lienzo. */
  bool openRasterLayer(const QString &path, bool zoomToExtent);

  /**
   * Carga 2..N raster de una seleccion como UN mosaico: abre las hojas en
   * paralelo con la ventana de progreso, las anade conforme llegan y, al
   * terminar, prepara la replica piramidal (tambien con progreso).
   */
  void startMosaicLoad(const QStringList &paths);

  /** Lote de hojas abiertas: se anade al mosaico y se repinta. */
  void onMosaicTilesReady(const QVector<std::shared_ptr<RasterLayer>> &tiles, int loaded, int total);

  /** Fin de la apertura de hojas: pasa a la replica o cierra la carga. */
  void onMosaicLoadFinished(int loaded, int failed, bool cancelled);

  /** Fase 2: replica piramidal del mosaico en segundo plano. */
  void startReplicaPhase();

  void onReplicaProgress(int percent, const QString &message);
  void onReplicaFinished(const MosaicReplicaState &state);

  /** Cierra la ventana de progreso, encuadra y resume (errores incluidos). */
  void finishMosaicLoad();

  /** Pide reconstruir el panel como mucho una vez cada 250 ms. */
  void scheduleLayerPanelRefresh();

  /** Muestra u oculta el indicador de carga de la barra de estado. */
  void setLoadIndicatorVisible(bool visible);

  /**
   * Encuadra la union de las capas y raster abiertos en la tanda actual. Se hace
   * al terminar (no capa a capa) para que un archivo con varias capas, o una
   * tanda de archivos, se vea entero: encuadrar solo la primera capa dejaria las
   * demas fuera de la vista aunque el panel las liste.
   */
  void frameLoadedBatch();

  MapCanvas *mCanvas = nullptr;
  LayerPanel *mLayerPanel = nullptr;
  AttributeTableModel *mAttributeModel = nullptr;
  QTableView *mAttributeView = nullptr;
  QDockWidget *mLayerDock = nullptr;
  QDockWidget *mAttributeDock = nullptr;
  QDockWidget *mIdentifyDock = nullptr;
  QDockWidget *mGridDock = nullptr;
  IdentifyPanel *mIdentifyPanel = nullptr;
  GridPanel *mGridPanel = nullptr;
  VectorLayerLoader *mLoader = nullptr;
  std::shared_ptr<RasterLayer> mCurrentRaster;

  // Mosaicos: apertura de hojas en paralelo, replica en segundo plano y ventana
  // de progreso de las dos fases.
  MosaicLoader *mMosaicLoader = nullptr;
  MosaicReplicaJob *mReplicaJob = nullptr;
  LoadProgressDialog *mLoadDialog = nullptr;
  std::shared_ptr<RasterMosaic> mCurrentMosaic;
  std::shared_ptr<RasterMosaic> mLoadingMosaic;
  QStringList mLoadingRasterPaths;
  QStringList mLoadFailures;
  QTimer *mPanelTimer = nullptr;
  bool mPanelDirty = false;

  /** Proyecto QGIS abierto (nulo si se esta viendo solo capas sueltas). */
  std::unique_ptr<QgisProject> mProject;
  QString mProjectPath;
  /** Ids de las capas vectoriales en el orden en que se piden al cargador. */
  QStringList mPendingProjectIds;
  QHash<QString, std::shared_ptr<VectorLayer>> mProjectVectorLayers;
  QHash<QString, std::shared_ptr<RasterLayer>> mProjectRasterLayers;
  /** Capas del proyecto que no se pudieron abrir, con el motivo. */
  QStringList mUnavailableProjectLayers;
  bool mProjectLoadActive = false;
  /** Firma del estado guardado; si cambia, el proyecto esta modificado. */
  QByteArray mSavedProjectSignature;
  bool mSearchAllLayers = false;
  QPointF mLastIdentifyPoint;
  bool mHasLastIdentifyPoint = false;

  QLabel *mCoordinateLabel = nullptr;
  QLabel *mScaleLabel = nullptr;
  QLabel *mCrsLabel = nullptr;
  QLabel *mRenderLabel = nullptr;
  QLabel *mLoadLabel = nullptr;
  QProgressBar *mLoadProgress = nullptr;
  QToolButton *mCancelLoadButton = nullptr;

  QMenu *mRecentMenu = nullptr;
  QMenu *mViewMenu = nullptr;
  QAction *mOpenAction = nullptr;
  QAction *mOpenProjectAction = nullptr;
  QAction *mPostgisAction = nullptr;
  QAction *mSaveProjectAction = nullptr;
  QAction *mSaveProjectAsAction = nullptr;
  QAction *mSampleAction = nullptr;
  QAction *mCloseAction = nullptr;
  QAction *mCloseAllAction = nullptr;
  QAction *mQuitAction = nullptr;
  QAction *mZoomInAction = nullptr;
  QAction *mZoomOutAction = nullptr;
  QAction *mZoomFullAction = nullptr;
  QAction *mZoomLayerAction = nullptr;
  QAction *mStyleAction = nullptr;
  QAction *mLabelAction = nullptr;
  QAction *mShowLabelsAction = nullptr;
  QAction *mAttributeAction = nullptr;
  QAction *mIdentifyAction = nullptr;
  QAction *mAboutAction = nullptr;
  QAction *mSystemInfoAction = nullptr;

  QStringList mRecentFiles;
  QString mLastDirectory;
  bool mUpdatingUi = false;
  bool mRestoreSettings = true;

  /** Donde empieza la tanda de carga en curso y si hay que encuadrarla al final. */
  size_t mLoadStartVectorLayers = 0;
  size_t mLoadStartRasterLayers = 0;
  bool mLoadBatchPending = false;
};

} // namespace minigis
