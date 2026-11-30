cmake_minimum_required(VERSION 3.21)
project(lxqt-dashboard VERSION 0.27.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
include(GNUInstallDirs)

find_package(Qt6 6.4 REQUIRED COMPONENTS Core Gui Widgets DBus Xml)
find_package(PkgConfig REQUIRED)

# QtXdg is distributed with LXQt. Prefer its CMake package, but allow
# installations exporting only pkg-config metadata.
find_package(Qt6Xdg QUIET CONFIG)
if(TARGET Qt6Xdg::Qt6Xdg)
    set(DASHBOARD_XDG_TARGET Qt6Xdg::Qt6Xdg)
else()
    pkg_check_modules(QTXDG REQUIRED IMPORTED_TARGET Qt6Xdg)
    set(DASHBOARD_XDG_TARGET PkgConfig::QTXDG)
endif()

find_path(LXQT_PANEL_INCLUDE_DIR NAMES ilxqtpanelplugin.h
    PATH_SUFFIXES lxqt lxqt-panel lxqt-panel-qt6)
if(NOT LXQT_PANEL_INCLUDE_DIR)
    message(FATAL_ERROR "Could not find ilxqtpanelplugin.h. Install the LXQt panel development headers.")
endif()

# The panel plugin interface is implemented by lxqt-panel at runtime.
# Discover the plugin directory from the panel library, with an explicit
# override for distributions that use a different multiarch layout.
find_library(LXQT_PANEL_LIBRARY NAMES lxqt-panel)
# The panel plugin API is provided by the host process. Some distributions
# intentionally do not ship a linkable liblxqt-panel development library.
# A MODULE plugin can leave those symbols for the panel to resolve at load time.
if(NOT LXQT_PANEL_LIBRARY)
    message(STATUS "No linkable lxqt-panel library found; using host-resolved plugin symbols")
endif()

set(DASHBOARD_PLUGIN_DIR "" CACHE PATH "Absolute install directory for LXQt panel plugins (auto-detected if empty)")
if(NOT DASHBOARD_PLUGIN_DIR)
    if(LXQT_PANEL_LIBRARY)
        get_filename_component(_panel_libdir "${LXQT_PANEL_LIBRARY}" DIRECTORY)
    else()
        set(_panel_libdir "${CMAKE_INSTALL_FULL_LIBDIR}")
    endif()
    set(DASHBOARD_PLUGIN_DIR "${_panel_libdir}/lxqt-panel")
endif()

option(DASHBOARD_ENABLE_LXQT_GLOBALKEYS "Use LXQt global shortcut integration if available" ON)
option(DASHBOARD_ENABLE_KGLOBALACCEL "Use KDE global shortcut integration if available" OFF)

add_library(dashboard MODULE dashboard.cpp)
set_target_properties(dashboard PROPERTIES PREFIX "" OUTPUT_NAME "libdashboard")
target_include_directories(dashboard PRIVATE "${LXQT_PANEL_INCLUDE_DIR}")
target_link_libraries(dashboard PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::DBus Qt6::Xml
    "${DASHBOARD_XDG_TARGET}")
if(LXQT_PANEL_LIBRARY)
    target_link_libraries(dashboard PRIVATE "${LXQT_PANEL_LIBRARY}")
endif()

# Optional compositor-neutral Wayland overlay support. Fedora 45 provides
# layer-shell-qt-devel; builds without it retain the 022 fullscreen behaviour.
option(DASHBOARD_ENABLE_LAYER_SHELL "Use LayerShellQt for Wayland overlay surfaces when available" ON)
if(DASHBOARD_ENABLE_LAYER_SHELL)
    find_package(LayerShellQt QUIET CONFIG)
    if(TARGET LayerShellQt::Interface)
        target_link_libraries(dashboard PRIVATE LayerShellQt::Interface)
        target_compile_definitions(dashboard PRIVATE DASHBOARD_HAS_LAYER_SHELL)
        message(STATUS "Dashboard Wayland layer-shell overlay support enabled")
    else()
        message(STATUS "LayerShellQt not found; using original fullscreen implementation")
    endif()
endif()

if(DASHBOARD_ENABLE_LXQT_GLOBALKEYS)
    find_path(LXQT_GLOBALKEYS_INCLUDE_DIR NAMES lxqt-globalkeys.h
        PATH_SUFFIXES lxqt-globalkeys)
    find_library(LXQT_GLOBALKEYS_LIBRARY NAMES lxqt-globalkeys)
    if(LXQT_GLOBALKEYS_INCLUDE_DIR AND LXQT_GLOBALKEYS_LIBRARY)
        target_include_directories(dashboard PRIVATE "${LXQT_GLOBALKEYS_INCLUDE_DIR}")
        target_link_libraries(dashboard PRIVATE "${LXQT_GLOBALKEYS_LIBRARY}")
        target_compile_definitions(dashboard PRIVATE DASHBOARD_HAS_LXQT_GLOBALKEYS)
        message(STATUS "LXQt global shortcut support enabled")
    else()
        message(STATUS "LXQt global shortcut development files not found; support disabled")
    endif()
endif()

if(DASHBOARD_ENABLE_KGLOBALACCEL)
    find_package(KF6GlobalAccel QUIET CONFIG)
    if(TARGET KF6::GlobalAccel)
        target_link_libraries(dashboard PRIVATE KF6::GlobalAccel)
        target_compile_definitions(dashboard PRIVATE DASHBOARD_HAS_KGLOBALACCEL)
    else()
        message(FATAL_ERROR "DASHBOARD_ENABLE_KGLOBALACCEL requested but KF6GlobalAccel was not found")
    endif()
endif()

message(STATUS "Dashboard plugin install directory: ${DASHBOARD_PLUGIN_DIR}")
install(TARGETS dashboard LIBRARY DESTINATION "${DASHBOARD_PLUGIN_DIR}")
# Fail configuration if the desktop service cannot be discovered by LXQt Panel.
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/dashboard.desktop" DASHBOARD_SERVICE_TYPE
     REGEX "^ServiceTypes=LXQtPanel/Plugin$")
if(NOT DASHBOARD_SERVICE_TYPE)
    message(FATAL_ERROR "dashboard.desktop must declare ServiceTypes=LXQtPanel/Plugin")
endif()

install(FILES dashboard.desktop DESTINATION "${CMAKE_INSTALL_DATADIR}/lxqt/lxqt-panel")
