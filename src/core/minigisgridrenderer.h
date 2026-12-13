#pragma once

#include <QColor>
#include <QSize>
#include <QString>

class QPainter;
class QPen;

namespace minigis
{

/**
 * Modo visual de la grilla superpuesta al mapa.
 *
 *   * `Clean`: lineas finas y nitidas; es la reticula discreta.
 *   * `Saturate`: lineas mas gruesas y subdivisiones mas marcadas.
 *   * `Fade`: la grilla se difumina al acercarse a los bordes del lienzo.
 */
enum class GridMode
{
  Clean,
  Saturate,
  Fade
};

/** Nombre del modo tal como lo ve el usuario. */
QString gridModeName(GridMode mode);

/** Explicacion corta del modo, para tooltips y ayuda. */
QString gridModeDescription(GridMode mode);

/**
 * Configuracion de la grilla.
 *
 * Se mide en pixeles de pantalla: es una guia visual del lienzo, no una
 * reticula de coordenadas, asi que no depende del SRC ni del zoom.
 */
struct GridStyle
{
  bool visible = false;
  GridMode mode = GridMode::Clean;
  /** Separacion entre lineas principales, en pixeles. */
  int spacingPixels = 48;
  /** Lineas intermedias entre dos principales (0 = ninguna). */
  int subdivisions = 1;
  /** Rotacion alrededor del centro del lienzo, en grados. */
  double angleDegrees = 0.0;
  /** Opacidad de las lineas (0-100). */
  int opacity = 45;
  QColor color {72, 92, 112};
};

/**
 * Dibuja la grilla sobre un cuadro ya renderizado, encima del mapa y debajo de
 * etiquetas, seleccion y marcador.
 *
 * Se dibuja como superposicion, no dentro de la cache del cuadro: cambiar el
 * estilo se ve al instante y el paneo reutiliza la geometria sin invalidarla.
 */
class GridRenderer
{
public:
  /** Lo que dibujo el ultimo cuadro; lo usa --check-grid. */
  struct FrameStats
  {
    int majorLines = 0;
    int minorLines = 0;
    /** True si el espaciado es demasiado fino y no se dibujo nada. */
    bool skipped = false;
  };

  void paint(QPainter &painter, const QSize &size, const GridStyle &style);
  const FrameStats &lastStats() const { return mStats; }

private:
  void drawLines(QPainter &painter, const QSize &size, double step, int majorEvery, double angleDegrees,
                 const QPen &majorPen, const QPen &minorPen);

  FrameStats mStats;
};

} // namespace minigis
