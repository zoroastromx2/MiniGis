#include "minigisgridpanel.h"

#include <QCheckBox>
#include <QColorDialog>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QPushButton>
#include <QSpinBox>
#include <QVBoxLayout>

namespace minigis
{
namespace
{

void applyColorToButton(QPushButton *button, const QColor &color)
{
  button->setText(color.name(QColor::HexRgb).toUpper());
  button->setStyleSheet(QStringLiteral("background-color: %1; color: %2;")
                          .arg(color.name(QColor::HexRgb),
                               color.lightness() > 128 ? QStringLiteral("#202020")
                                                       : QStringLiteral("#f0f0f0")));
}

} // namespace

GridPanel::GridPanel(QWidget *parent)
  : QWidget(parent)
  , mColor(GridStyle().color)
{
  buildUi();
}

void GridPanel::buildUi()
{
  const GridStyle defaults;

  mVisibleCheck = new QCheckBox(QStringLiteral("Mostrar grilla"), this);
  mVisibleCheck->setChecked(defaults.visible);
  mVisibleCheck->setToolTip(QStringLiteral("Muestra u oculta la grilla sobre el mapa."));

  mModeCombo = new QComboBox(this);
  for (const GridMode mode : {GridMode::Clean, GridMode::Saturate, GridMode::Fade})
  {
    mModeCombo->addItem(gridModeName(mode), static_cast<int>(mode));
    mModeCombo->setItemData(mModeCombo->count() - 1, gridModeDescription(mode), Qt::ToolTipRole);
  }
  mModeCombo->setToolTip(QStringLiteral("Aspecto de las líneas."));

  mSpacingSpin = new QSpinBox(this);
  mSpacingSpin->setRange(4, 500);
  mSpacingSpin->setSuffix(QStringLiteral(" px"));
  mSpacingSpin->setValue(defaults.spacingPixels);
  mSpacingSpin->setToolTip(
    QStringLiteral("Separación entre líneas principales, en píxeles de pantalla."));

  mSubdivisionSpin = new QSpinBox(this);
  mSubdivisionSpin->setRange(0, 10);
  mSubdivisionSpin->setValue(defaults.subdivisions);
  mSubdivisionSpin->setToolTip(QStringLiteral("Líneas intermedias entre dos principales (0 = ninguna)."));

  mAngleSpin = new QDoubleSpinBox(this);
  mAngleSpin->setRange(-180.0, 180.0);
  mAngleSpin->setDecimals(1);
  mAngleSpin->setSingleStep(5.0);
  mAngleSpin->setSuffix(QStringLiteral(" grados"));
  mAngleSpin->setValue(defaults.angleDegrees);
  mAngleSpin->setToolTip(QStringLiteral("Rotación de la grilla alrededor del centro del mapa."));

  mOpacitySpin = new QSpinBox(this);
  mOpacitySpin->setRange(0, 100);
  mOpacitySpin->setSuffix(QStringLiteral(" %"));
  mOpacitySpin->setValue(defaults.opacity);
  mOpacitySpin->setToolTip(QStringLiteral("Opacidad de las líneas."));

  mColorButton = new QPushButton(this);
  connect(mColorButton, &QPushButton::clicked, this, &GridPanel::chooseColor);

  auto *form = new QFormLayout;
  form->addRow(QStringLiteral("Modo"), mModeCombo);
  form->addRow(QStringLiteral("Espaciado"), mSpacingSpin);
  form->addRow(QStringLiteral("Subdivisión"), mSubdivisionSpin);
  form->addRow(QStringLiteral("Ángulo"), mAngleSpin);
  form->addRow(QStringLiteral("Opacidad"), mOpacitySpin);
  form->addRow(QStringLiteral("Color"), mColorButton);

  mControls = new QWidget(this);
  mControls->setLayout(form);

  auto *layout = new QVBoxLayout(this);
  layout->addWidget(mVisibleCheck);
  layout->addWidget(mControls);
  layout->addStretch(1);
  layout->setContentsMargins(8, 8, 8, 8);

  connect(mVisibleCheck, &QCheckBox::toggled, this, &GridPanel::onControlChanged);
  connect(mModeCombo, &QComboBox::currentIndexChanged, this, &GridPanel::onControlChanged);
  connect(mSpacingSpin, qOverload<int>(&QSpinBox::valueChanged), this, &GridPanel::onControlChanged);
  connect(mSubdivisionSpin, qOverload<int>(&QSpinBox::valueChanged), this,
          &GridPanel::onControlChanged);
  connect(mAngleSpin, qOverload<double>(&QDoubleSpinBox::valueChanged), this,
          &GridPanel::onControlChanged);
  connect(mOpacitySpin, qOverload<int>(&QSpinBox::valueChanged), this, &GridPanel::onControlChanged);

  updateColorButton();
  updateEnabledState();
}

void GridPanel::onControlChanged()
{
  updateEnabledState();
  emit styleChanged();
}

void GridPanel::updateEnabledState()
{
  if (mControls)
    mControls->setEnabled(mVisibleCheck->isChecked());
}

void GridPanel::updateColorButton()
{
  applyColorToButton(mColorButton, mColor);
}

void GridPanel::chooseColor()
{
  const QColor chosen = QColorDialog::getColor(mColor, this, QStringLiteral("Color de la grilla"));
  if (!chosen.isValid())
    return;

  mColor = chosen;
  updateColorButton();
  emit styleChanged();
}

GridStyle GridPanel::style() const
{
  GridStyle result;
  result.visible = mVisibleCheck->isChecked();
  result.mode = static_cast<GridMode>(mModeCombo->currentData().toInt());
  result.spacingPixels = mSpacingSpin->value();
  result.subdivisions = mSubdivisionSpin->value();
  result.angleDegrees = mAngleSpin->value();
  result.opacity = mOpacitySpin->value();
  result.color = mColor;
  return result;
}

} // namespace minigis
