#pragma once

#include "minigisgridrenderer.h"

#include <QWidget>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QPushButton;
class QSpinBox;

namespace minigis
{

/**
 * Panel de la grilla del lienzo.
 *
 * No guarda estado propio: construye un GridStyle con los valores de los
 * controles y avisa cuando cambia algo. El lienzo es quien dibuja.
 */
class GridPanel : public QWidget
{
  Q_OBJECT

public:
  explicit GridPanel(QWidget *parent = nullptr);

  /** Configuracion que reflejan los controles en este momento. */
  GridStyle style() const;

signals:
  /** Cambio cualquier control; el receptor debe releer style(). */
  void styleChanged();

private:
  void buildUi();
  void onControlChanged();
  void updateEnabledState();
  void updateColorButton();
  void chooseColor();

  QCheckBox *mVisibleCheck = nullptr;
  QComboBox *mModeCombo = nullptr;
  QSpinBox *mSpacingSpin = nullptr;
  QSpinBox *mSubdivisionSpin = nullptr;
  QDoubleSpinBox *mAngleSpin = nullptr;
  QSpinBox *mOpacitySpin = nullptr;
  QPushButton *mColorButton = nullptr;
  QWidget *mControls = nullptr;
  QColor mColor;
};

} // namespace minigis
