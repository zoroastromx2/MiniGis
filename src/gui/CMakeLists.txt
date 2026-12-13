############################################################
# minigis_gui: widgets (lienzo, panel de capas, tabla de atributos).
# Depende de minigis_core, igual que qgis_gui depende de qgis_core.

set(MINIGIS_GUI_SRCS
  minigismapcanvas.h
  minigismapcanvas.cpp
  minigisgridpanel.h
  minigisgridpanel.cpp
  minigisattributetablemodel.h
  minigisattributetablemodel.cpp
  minigisloadprogressdialog.h
  minigisloadprogressdialog.cpp
  minigislayerpanel.h
  minigislayerpanel.cpp
  minigisidentifypanel.h
  minigisidentifypanel.cpp
  minigisstyledialog.h
  minigisstyledialog.cpp
  minigisrasterstyledialog.h
  minigisrasterstyledialog.cpp
  minigislabeldialog.h
  minigislabeldialog.cpp
  minigispostgisdialog.h
  minigispostgisdialog.cpp
  minigisaboutdialog.h
  minigisaboutdialog.cpp
  minigismainwindow.h
  minigismainwindow.cpp
)

add_library(minigis_gui STATIC ${MINIGIS_GUI_SRCS})
add_library(MiniGIS::gui ALIAS minigis_gui)

target_include_directories(minigis_gui PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")

target_link_libraries(minigis_gui
  PUBLIC
    minigis_core
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
  PRIVATE
    MiniGIS::optimizations
)

set_target_properties(minigis_gui PROPERTIES AUTOMOC ON)
