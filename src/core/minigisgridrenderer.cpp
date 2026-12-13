#include "minigisgridrenderer.h"

#include <QBrush>
#include <QPainter>
#include <QPen>
#include <QPointF>
#include <QRadialGradient>
#include <QtMath>

#include <algorithm>
#include <cmath>

namespace minigis
{
namespace
{

/** Por debajo de esta separacion la reticula deja de ser una guia legible. */
constexpr int kMinimumSpacingPixels = 4;

/** Las subdivisiones se omiten si quedan mas juntas que esto. */
constexpr double kMinimumMinorSpacingPixels = 3.0;

/**
 * Tope de lineas por eje. Con el espaciado minimo y un lienzo normal nunca se
 * alcanza; existe para que un tamano absurdo no bloquee la interfaz.
 */
constexpr int kMaximumLinesPerAxis = 4000;

} // namespace

QString gridModeName(GridMode mode)
{
  switch (mode)
  {
  case GridMode::Clean:
    return QStringLiteral("Limpia");
  case GridMode::Saturate:
    return QStringLiteral("Satura");
  case GridMode::Fade:
    return QStringLiteral("Desvanece");
  }
  return QStringLiteral("Limpia");
}

QString gridModeDescription(GridMode mode)
{
  switch (mode)
  {
  case GridMode::Clean:
    return QStringLiteral("Líneas finas y nítidas.");
  case GridMode::Saturate:
    return QStringLiteral("Líneas gruesas y subdivisiones marcadas.");
  case GridMode::Fade:
    return QStringLiteral("La grilla se difumina hacia los bordes.");
  }
  return QString();
}

void GridRenderer::paint(QPainter &painter, const QSize &size, const GridStyle &style)
{
  mStats = FrameStats();

  if (!style.visible || size.isEmpty() || style.opacity <= 0 || !std::isfinite(style.angleDegrees))
    return;

  if (style.spacingPixels < kMinimumSpacingPixels)
  {
    mStats.skipped = true;
    return;
  }

  const int stepCount = std::max(0, style.subdivisions) + 1;
  const double minorStep = static_cast<double>(style.spacingPixels) / stepCount;
  const bool drawMinors = style.subdivisions > 0 && minorStep >= kMinimumMinorSpacingPixels;
  const double step = drawMinors ? minorStep : static_cast<double>(style.spacingPixels);
  const int majorEvery = drawMinors ? stepCount : 1;

  const int alpha = std::clamp(style.opacity, 0, 100) * 255 / 100;
  const qreal majorWidth = style.mode == GridMode::Saturate ? 2.0 : 1.0;

  QPen majorPen;
  QPen minorPen;
  if (style.mode == GridMode::Fade)
  {
    // El desvanecido es un degradado radial de alfa aplicado al lapiz: la
    // opacidad varia a lo largo de cada linea sin dibujar una capa aparte.
    const QPointF center(size.width() / 2.0, size.height() / 2.0);
    const qreal radius =
      std::hypot(static_cast<double>(size.width()), static_cast<double>(size.height())) / 2.0;
    const auto fadeBrush = [&style, center, radius](int lineAlpha) {
      QRadialGradient gradient(center, radius);
      QColor start = style.color;
      start.setAlpha(lineAlpha);
      QColor middle = style.color;
      middle.setAlpha(static_cast<int>(lineAlpha * 0.88));
      QColor end = style.color;
      end.setAlpha(0);
      gradient.setColorAt(0.0, start);
      gradient.setColorAt(0.35, middle);
      gradient.setColorAt(1.0, end);
      return QBrush(gradient);
    };

    majorPen = QPen(fadeBrush(alpha), majorWidth);
    minorPen = QPen(fadeBrush(alpha / 2), 1.0);
  }
  else
  {
    QColor majorColor = style.color;
    majorColor.setAlpha(alpha);
    QColor minorColor = style.color;
    minorColor.setAlpha(static_cast<int>(alpha * (style.mode == GridMode::Saturate ? 0.8 : 0.5)));

    majorPen = QPen(majorColor);
    majorPen.setWidthF(majorWidth);
    minorPen = QPen(minorColor);
    minorPen.setWidthF(1.0);
  }

  majorPen.setCapStyle(Qt::FlatCap);
  minorPen.setCapStyle(Qt::FlatCap);

  drawLines(painter, size, step, majorEvery, style.angleDegrees, majorPen, minorPen);
}

void GridRenderer::drawLines(QPainter &painter, const QSize &size, double step, int majorEvery,
                             double angleDegrees, const QPen &majorPen, const QPen &minorPen)
{
  const double centerX = size.width() / 2.0;
  const double centerY = size.height() / 2.0;
  const double radians = qDegreesToRadians(angleDegrees);
  const double cosA = std::cos(radians);
  const double sinA = std::sin(radians);

  // Extension del lienzo proyectada sobre los dos ejes de la grilla. Asi solo se
  // recorren las lineas que de verdad cortan la vista, tambien con la grilla
  // girada.
  double minU = 0.0;
  double maxU = 0.0;
  double minV = 0.0;
  double maxV = 0.0;
  bool firstCorner = true;
  for (int corner = 0; corner < 4; ++corner)
  {
    const double dx = ((corner & 1) != 0 ? size.width() : 0.0) - centerX;
    const double dy = ((corner & 2) != 0 ? size.height() : 0.0) - centerY;
    const double u = dx * cosA + dy * sinA;
    const double v = -dx * sinA + dy * cosA;

    if (firstCorner)
    {
      minU = maxU = u;
      minV = maxV = v;
      firstCorner = false;
    }
    else
    {
      minU = std::min(minU, u);
      maxU = std::max(maxU, u);
      minV = std::min(minV, v);
      maxV = std::max(maxV, v);
    }
  }

  const auto firstIndex = [step](double lowest) {
    return static_cast<int>(std::ceil(lowest / step - 1e-9));
  };
  const auto lastIndex = [step](double highest) {
    return static_cast<int>(std::floor(highest / step + 1e-9));
  };

  const int firstU = firstIndex(minU);
  const int lastU = lastIndex(maxU);
  const int firstV = firstIndex(minV);
  const int lastV = lastIndex(maxV);

  if (lastU < firstU || lastV < firstV
      || static_cast<qint64>(lastU) - firstU + 1 > kMaximumLinesPerAxis
      || static_cast<qint64>(lastV) - firstV + 1 > kMaximumLinesPerAxis)
  {
    mStats.skipped = true;
    return;
  }

  const auto drawLine = [&](int index, const QPointF &p1, const QPointF &p2) {
    const bool major =
      majorEvery <= 1 || ((index % majorEvery) + majorEvery) % majorEvery == 0;
    painter.setPen(major ? majorPen : minorPen);
    painter.drawLine(p1, p2);
    if (major)
      ++mStats.majorLines;
    else
      ++mStats.minorLines;
  };

  // Lineas paralelas al eje v (coordenada u constante).
  for (int index = firstU; index <= lastU; ++index)
  {
    const double offset = index * step;
    const QPointF p1(centerX + offset * cosA - minV * sinA, centerY + offset * sinA + minV * cosA);
    const QPointF p2(centerX + offset * cosA - maxV * sinA, centerY + offset * sinA + maxV * cosA);
    drawLine(index, p1, p2);
  }

  // Lineas paralelas al eje u (coordenada v constante).
  for (int index = firstV; index <= lastV; ++index)
  {
    const double offset = index * step;
    const QPointF p1(centerX + minU * cosA - offset * sinA, centerY + minU * sinA + offset * cosA);
    const QPointF p2(centerX + maxU * cosA - offset * sinA, centerY + maxU * sinA + offset * cosA);
    drawLine(index, p1, p2);
  }
}

} // namespace minigis
