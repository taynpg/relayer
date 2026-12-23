cmake_minimum_required(VERSION 3.25)

project(relayer
    VERSION 0.7.0
    DESCRIPTION "Relay server and clients for peer-to-peer file transfer"
    HOMEPAGE_URL "https://github.com/taynpg/relayer"
    LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_INCLUDE_CURRENT_DIR ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# All executables land in <build>/bin so the packaging script finds them in
# one predictable place (Script/PackBuild.py -> find_exes).
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
foreach(cfg ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER ${cfg} CFG)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_${CFG} ${CMAKE_BINARY_DIR}/bin)
endforeach()

# A few explicit options; packaging turns tests off and warnings into errors.
option(RELAYER_BUILD_TESTS "Build unit and integration tests" ON)
option(RELAYER_WERROR "Treat warnings as errors" OFF)
option(RELAYER_BUILD_PLUGIN_EXAMPLE "Build example C ABI plugin DLL" ON)

if(RELAYER_WERROR)
    if(MSVC)
        add_compile_options(/W4 /WX)
    else()
        add_compile_options(-Wall -Wextra -Wpedantic -Werror)
    endif()
endif()

find_package(Qt6 6.2 REQUIRED COMPONENTS Core Network Widgets)
qt_standard_project_setup()

# Embed the short HEAD commit into UI/startup strings so a running binary can
# be identified without guessing which checkout it came from. Source archives
# without .git fall back to "unknown"; RELAYER_COMMIT can be overridden by a
# packager that builds from an exported tree.
find_package(Git QUIET)
set(RELAYER_COMMIT "unknown")
if(GIT_FOUND AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.git")
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" rev-parse --short=7 HEAD
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE RELAYER_GIT_COMMIT
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
    if(RELAYER_GIT_COMMIT)
        set(RELAYER_COMMIT "${RELAYER_GIT_COMMIT}")
    endif()
endif()

# relayer.qrc supplies the runtime window/taskbar icon (:/Resource/Gui.ico).
# AUTORCC is not enabled by qt_standard_project_setup() here, so opt in
# explicitly; otherwise the .qrc is silently ignored by the build.
set(CMAKE_AUTORCC ON)

# Windows exe icons + version info (cmake/ExeInfo.cmake). RC is Windows-only.
if(WIN32)
    enable_language(RC)
endif()
set(RELAYER_ICON_DIR ${CMAKE_CURRENT_SOURCE_DIR}/app/Resource)
include(cmake/ExeInfo.cmake)

# SingleApplication defaults target Qt5/QCoreApplication; this project is
# Qt6 Widgets, so both must be set before add_subdirectory (same as relayFile).
set(QT_DEFAULT_MAJOR_VERSION 6)
set(QAPPLICATION_CLASS QApplication)
add_subdirectory(Third/SingleApplication)

# ---------------------------------------------------------------------------
# lz4: vendored block-compression core (just lz4.c/.h, BSD-2-Clause).
# Kept as its own target so third-party C code is not subjected to our
# -Wall -Wextra -Wpedantic -Werror flags (which target our own C++ code).
# ---------------------------------------------------------------------------
add_library(lz4 STATIC Third/lz4/lz4.c)
target_include_directories(lz4 PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Third/lz4")
set_target_properties(lz4 PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON)
if(MSVC)
    target_compile_options(lz4 PRIVATE /W0)
else()
    target_compile_options(lz4 PRIVATE -w)
endif()

# ---------------------------------------------------------------------------
# relayer_core: wire protocol, framing, authentication and shared value types
# ---------------------------------------------------------------------------
add_library(relayer_core STATIC
    src/core/protocol.cpp
    src/core/framecodec.cpp
    src/core/auth.cpp
    src/core/messages.cpp
    src/core/client_id.cpp
    src/core/config_path.cpp
    src/core/instance_lock.cpp
    src/core/path_util.cpp
    src/core/quick_check.cpp
    src/core/layer_archive.cpp
    src/core/platform.cpp)
target_include_directories(relayer_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src/core")
target_link_libraries(relayer_core PUBLIC Qt6::Core Qt6::Network lz4)
# Single source of truth: applicationVersion() lives in core, so every client,
# server, test and the GUI title must see the same PROJECT_VERSION. Commit is
# also public so versionWithRevision() is identical in every target.
target_compile_definitions(relayer_core PUBLIC
    RELAYER_VERSION="${PROJECT_VERSION}"
    RELAYER_COMMIT="${RELAYER_COMMIT}")

# ---------------------------------------------------------------------------
# relayerd: relay server
# ---------------------------------------------------------------------------
add_executable(relayerd
    src/server/main.cpp
    src/server/client_session.cpp
    src/server/session_registry.cpp
    src/server/relay_server.cpp)
target_include_directories(relayerd PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/server")
target_link_libraries(relayerd PRIVATE relayer_core)
relayer_embed_exe_info(relayerd ${RELAYER_ICON_DIR}/Server.ico "relay server")

# ---------------------------------------------------------------------------
# relayer-cli: unattended peer client
# ---------------------------------------------------------------------------
add_executable(relayer-cli
    src/cli/main.cpp
    src/client/relay_client.cpp
    src/client/file_service.cpp
    src/client/task_service.cpp)
target_include_directories(relayer-cli PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/client")
target_link_libraries(relayer-cli PRIVATE relayer_core)
relayer_embed_exe_info(relayer-cli ${RELAYER_ICON_DIR}/Client.ico "relay CLI client")

# ---------------------------------------------------------------------------
# relayer: GUI client
# ---------------------------------------------------------------------------
add_executable(relayer WIN32
    src/gui/main.cpp
    src/gui/mainwindow.cpp
    src/gui/filebrowserwidget.cpp
    src/gui/checkablecombobox.cpp
    src/gui/transferdialog.cpp
    src/gui/conflictdialog.cpp
    src/gui/checkwaitdialog.cpp
    src/gui/mappingwidget.cpp
    src/gui/taskwidget.cpp
    src/gui/pluginhost.cpp
    src/gui/pluginwidget.cpp
    src/client/relay_client.cpp
    src/client/file_service.cpp
    src/client/task_service.cpp
    app/relayer.qrc)
target_include_directories(relayer PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src/client"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/gui")
target_link_libraries(relayer PRIVATE relayer_core Qt6::Widgets SingleApplication::SingleApplication)
relayer_embed_exe_info(relayer ${RELAYER_ICON_DIR}/Gui.ico "relayer GUI client")

if(RELAYER_BUILD_PLUGIN_EXAMPLE)
    add_subdirectory(plugins/example)
endif()

# ---------------------------------------------------------------------------
# tests
# ---------------------------------------------------------------------------
if(RELAYER_BUILD_TESTS)
    enable_testing()
    find_package(Qt6 REQUIRED COMPONENTS Test)

    add_executable(test_protocol tests/test_protocol.cpp)
    target_link_libraries(test_protocol PRIVATE relayer_core Qt6::Test Qt6::Widgets)
    add_test(NAME protocol COMMAND test_protocol)

    add_executable(test_layer tests/test_layer.cpp)
    target_link_libraries(test_layer PRIVATE relayer_core Qt6::Test Qt6::Widgets)
    add_test(NAME layer COMMAND test_layer)

    add_executable(test_integration tests/test_integration.cpp
        src/gui/transferdialog.cpp
        src/gui/conflictdialog.cpp
        src/gui/checkwaitdialog.cpp
        src/client/relay_client.cpp
        src/client/file_service.cpp
        src/client/task_service.cpp
        src/server/client_session.cpp
        src/server/session_registry.cpp
        src/server/relay_server.cpp)
    target_include_directories(test_integration PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src/client"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/server"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/gui")
    target_link_libraries(test_integration PRIVATE relayer_core Qt6::Test Qt6::Widgets)
    add_test(NAME integration COMMAND test_integration)
endif()

message(STATUS "")
message(STATUS "relayer ${PROJECT_VERSION} (${CMAKE_BUILD_TYPE})")
message(STATUS "  compiler : ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")
message(STATUS "  commit   : ${RELAYER_COMMIT}")
message(STATUS "  tests    : ${RELAYER_BUILD_TESTS}")
message(STATUS "  plugin ex: ${RELAYER_BUILD_PLUGIN_EXAMPLE}")
message(STATUS "  werror   : ${RELAYER_WERROR}")
message(STATUS "  output   : ${CMAKE_BINARY_DIR}/bin")
message(STATUS "")
