# SDD-016: the CpapDash supervisor.
#
# One Qt Widgets application replacing the C# WinForms tray, and providing the
# shell macOS and Linux never got at all. It OWNS the hms_cpap process: the OS
# starts the supervisor at login and knows nothing else.
#
# Guarded by BUILD_SUPERVISOR (default OFF) in the top-level CMakeLists, so a
# machine without Qt builds the service exactly as before.

cmake_minimum_required(VERSION 3.16)

# Configurable two ways, from the SAME file:
#
#   - as part of hms-cpap, via -DBUILD_SUPERVISOR=ON at the top level. This is
#     what CI does, so the supervisor ships from the same build and the same
#     release as the service it supervises.
#
#   - on its own, by pointing cmake straight at desktop/qt. The supervisor needs
#     Qt and nlohmann and nothing else -- not Drogon, not libpqxx, not the MQTT
#     stack -- so a developer changing a dialog should not wait for the service's
#     entire dependency graph to configure. On Windows that is the difference
#     between a minute and the better part of an hour.
#
# HMS_CPAP_ROOT is how the standalone build finds the two things it borrows: the
# include tree and CardLayout.cpp.
if(NOT DEFINED PROJECT_NAME)
    project(cpapdash_supervisor CXX)
    set(CMAKE_CXX_STANDARD 17)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    get_filename_component(HMS_CPAP_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
    if(NOT DEFINED HMS_CPAP_VERSION)
        file(READ "${HMS_CPAP_ROOT}/VERSION" HMS_CPAP_VERSION)
        string(STRIP "${HMS_CPAP_VERSION}" HMS_CPAP_VERSION)
    endif()
    # Four numbers for supervisor.rc's FILEVERSION, as the top level sets it.
    string(REGEX MATCH "^([0-9]+)\\.([0-9]+)\\.([0-9]+)" _hms_v "${HMS_CPAP_VERSION}")
    if(_hms_v)
        set(HMS_CPAP_VERSION_RC "${CMAKE_MATCH_1},${CMAKE_MATCH_2},${CMAKE_MATCH_3},0")
    else()
        set(HMS_CPAP_VERSION_RC "0,0,0,0")
    endif()
else()
    set(HMS_CPAP_ROOT "${CMAKE_SOURCE_DIR}")
endif()

# WebSockets: SDD-073's setup steps wait on the service's watch socket.
find_package(Qt6 6.5 REQUIRED COMPONENTS Widgets Network WebSockets)

qt_standard_project_setup()

# HmsCpapInstaller (was CpapDashDesktop until 5.6.1): "CpapDash Desktop" is the
# name of a different, cloud app now, and two apps by one name confuse users.
# Machines installed before keep working through the upgrade: the installer
# deletes the old exe and its shortcuts, points the existing "CpapDashDesktop"
# Run value (the name is kept, nobody sees it) at the new exe, and starts the
# tray after a silent update; a Mac's new disk image carries a CpapDash.app
# link to HmsCpap.app, which is what an old updater looks for.
set(SUPERVISOR_TARGET HmsCpapInstaller)

qt_add_executable(${SUPERVISOR_TARGET}
    WIN32 MACOSX_BUNDLE
    main.cpp

    core/pure/PreflightReport.cpp
    core/pure/ConfigModel.cpp
    core/pure/FieldSpec.cpp
    core/pure/ConfigGate.cpp
    core/pure/PendingUpdate.cpp
    core/pure/SourceChoice.cpp
    core/pure/BridgeSetup.cpp
    core/pure/BridgeText.cpp
    core/pure/HelperSetup.cpp

    core/qt/PreflightRunner.cpp
    core/qt/ChildProcess.cpp
    core/qt/CardDrive.cpp

    app/SingleInstance.cpp
    app/Autostart.cpp

    ui/TrayShell.cpp
    ui/DashboardWindow.cpp
    ui/SettingsDialog.cpp
    ui/ConfiguratorWindow.cpp
    ui/StartupWindow.cpp
    ui/BridgeSetupWindow.cpp
    ui/HelperWindows.cpp
)

target_include_directories(${SUPERVISOR_TARGET} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/core/pure
    ${CMAKE_CURRENT_SOURCE_DIR}/core/qt
    ${CMAKE_CURRENT_SOURCE_DIR}/app
    ${CMAKE_CURRENT_SOURCE_DIR}/ui
)

# Exactly ONE file from the service is compiled in, and it is deliberate:
# CardLayout is pure (std::filesystem and nothing else) and is the only thing
# that can tell a directory picker whether the folder the user chose is a card
# root. There is no HTTP endpoint for that question.
#
# The rule this list encodes: the supervisor gets what it needs by RUNNING
# hms_cpap or by talking HTTP to it. The moment a second .cpp appears here, the
# GUI has started absorbing the service and can begin to disagree with it.
target_sources(${SUPERVISOR_TARGET} PRIVATE
    ${HMS_CPAP_ROOT}/src/utils/CardLayout.cpp
)
target_include_directories(${SUPERVISOR_TARGET} PRIVATE ${HMS_CPAP_ROOT}/include)

# nlohmann/json is header-only and is the only non-Qt dependency. In the
# in-project build it comes from the service's own dependency graph; standalone,
# it may not be installed at all -- and requiring a developer to set up vcpkg to
# edit a dialog defeats the point of the standalone path. Fetch the single
# header instead when it is absent.
find_package(nlohmann_json QUIET)
if(NOT nlohmann_json_FOUND)
    include(FetchContent)
    FetchContent_Declare(nlohmann_json
        URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz)
    set(JSON_BuildTests OFF CACHE INTERNAL "")
    FetchContent_MakeAvailable(nlohmann_json)
endif()

target_link_libraries(${SUPERVISOR_TARGET} PRIVATE
    Qt6::Widgets
    Qt6::Network
    Qt6::WebSockets
    nlohmann_json::nlohmann_json
)

# The dashboard in a window of the app's own (ui/DashboardWindow), shown by the
# SYSTEM's web view through Qt WebView: WKWebView on macOS, Edge WebView2 on
# Windows. Nothing is bundled to render it, unlike Qt WebEngine, which ships a
# whole browser. The C++ class (QWebView) and the WebView2 backend arrived in
# Qt 6.11, so an older Qt, or one without the module, builds as before and the
# dashboard opens in the browser.
find_package(Qt6 6.11 QUIET COMPONENTS WebView)
if(Qt6WebView_FOUND)
    target_link_libraries(${SUPERVISOR_TARGET} PRIVATE Qt6::WebView)
    target_compile_definitions(${SUPERVISOR_TARGET} PRIVATE HMS_DESKTOP_WEBVIEW=1)
    message(STATUS "Desktop: the dashboard opens in the app's own window (Qt WebView ${Qt6WebView_VERSION})")
else()
    message(STATUS "Desktop: no Qt WebView 6.11+, the dashboard opens in the browser")
endif()

# SDD-073 section 5: one picture per hardware step. ONE copy, in the web
# app's public folder, so the desktop setup and the web wizard show the same
# files. Only
# the PNG stills are compiled in: the animated .webp beside some of them is
# for the web wizard (no WebP plugin in the Windows Qt install).
set(BRIDGE_PICTURES_DIR "${HMS_CPAP_ROOT}/frontend/public/setup/sleep-bridge")
qt_add_resources(${SUPERVISOR_TARGET} "bridge_pictures"
    PREFIX "/bridge"
    BASE   "${BRIDGE_PICTURES_DIR}"
    FILES
        ${BRIDGE_PICTURES_DIR}/d1-card-into-computer.png
        ${BRIDGE_PICTURES_DIR}/d2a-card-into-bridge.png
        ${BRIDGE_PICTURES_DIR}/d2b-bridge-onto-extender.png
        ${BRIDGE_PICTURES_DIR}/d2c-power.png
        ${BRIDGE_PICTURES_DIR}/d3-join-bridge-wifi.png
        ${BRIDGE_PICTURES_DIR}/d5a-into-machine.png
        ${BRIDGE_PICTURES_DIR}/d5b-power-cycle.png
)

# Compiled-in icons: a desktop app that loads its icon off disk shows a blank
# square the moment someone moves the folder.
qt_add_resources(${SUPERVISOR_TARGET} "icons"
    PREFIX "/icons"
    BASE   "${CMAKE_CURRENT_SOURCE_DIR}/resources"
    FILES
        # Colour family: Windows and Linux tray areas.
        resources/tray-running.png
        resources/tray-running@2x.png
        resources/tray-starting.png
        resources/tray-starting@2x.png
        resources/tray-stopped.png
        resources/tray-stopped@2x.png
        resources/tray-problem.png
        resources/tray-problem@2x.png

        # Template family: the macOS menu bar tints these itself. Both families
        # ship on every platform -- they are a few KB, and leaving one out is a
        # blank status icon on exactly one OS, which is precisely the kind of
        # thing that gets discovered by a user rather than a build.
        resources/mono-running.png
        resources/mono-running@2x.png
        resources/mono-starting.png
        resources/mono-starting@2x.png
        resources/mono-stopped.png
        resources/mono-stopped@2x.png
        resources/mono-problem.png
        resources/mono-problem@2x.png

        resources/app-256.png

        # Scrollbar arrows. Qt cannot draw these from a stylesheet, so they are
        # assets like everything else.
        resources/arrow-up.png
        resources/arrow-up@2x.png
        resources/arrow-down.png
        resources/arrow-down@2x.png
)

if(APPLE)
    # The Sleep Bridge setup hears a card's volume finish mounting from
    # DiskArbitration (core/qt/CardDrive.cpp).
    target_link_libraries(${SUPERVISOR_TARGET} PRIVATE
        "-framework DiskArbitration" "-framework CoreFoundation")

    # The icon has to be COPIED INTO the bundle, not merely named in the plist.
    # Info.plist declares CFBundleIconFile, but a bundle with no Resources
    # directory just shows the generic application icon, which is what shipped
    # until this was noticed.
    set(SUPERVISOR_ICNS "${CMAKE_CURRENT_SOURCE_DIR}/resources/cpapdash.icns")
    target_sources(${SUPERVISOR_TARGET} PRIVATE "${SUPERVISOR_ICNS}")
    set_source_files_properties("${SUPERVISOR_ICNS}" PROPERTIES
        MACOSX_PACKAGE_LOCATION "Resources")

    # SDD-041 D9: the helper that swaps the whole bundle. It ships INSIDE the
    # bundle so it is signed and notarised with it, and the supervisor copies it
    # out to a temp file before running it, since the bundle is what it replaces.
    set(UPDATE_HELPER "${HMS_CPAP_ROOT}/packaging/update/cpapdash-update.sh")
    target_sources(${SUPERVISOR_TARGET} PRIVATE "${UPDATE_HELPER}")
    set_source_files_properties("${UPDATE_HELPER}" PROPERTIES
        MACOSX_PACKAGE_LOCATION "Resources")

    # LSUIElement: a menu bar app with no Dock icon and no menu bar of its own.
    # Without it the supervisor shows up in the Dock and in Cmd-Tab like a
    # document app, which is wrong for something whose whole job is to sit in
    # the status area.
    set_target_properties(${SUPERVISOR_TARGET} PROPERTIES
        MACOSX_BUNDLE_BUNDLE_NAME        "HmsCpap"
        MACOSX_BUNDLE_GUI_IDENTIFIER     "com.hms.cpapdash.supervisor"
        MACOSX_BUNDLE_BUNDLE_VERSION     "${HMS_CPAP_VERSION}"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${HMS_CPAP_VERSION}"
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/resources/Info.plist.in"
    )
endif()

if(WIN32)
    # Gives the exe its icon in Explorer, the taskbar, and Add/Remove Programs
    # (installer.iss points UninstallDisplayIcon at the exe itself).
    configure_file(resources/supervisor.rc.in
                   "${CMAKE_CURRENT_BINARY_DIR}/supervisor.rc" @ONLY)
    target_sources(${SUPERVISOR_TARGET} PRIVATE
                   "${CMAKE_CURRENT_BINARY_DIR}/supervisor.rc")
endif()

message(STATUS "  Supervisor:      ${SUPERVISOR_TARGET} (Qt ${Qt6_VERSION})")
