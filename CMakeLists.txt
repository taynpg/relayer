cmake_minimum_required(VERSION 3.25)

project(relayer
    VERSION 0.1.0
    DESCRIPTION "Relay server and clients for peer-to-peer file transfer"
    LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_INCLUDE_CURRENT_DIR ON)

find_package(Qt6 6.2 REQUIRED COMPONENTS Core Network Widgets)
qt_standard_project_setup()

# ---------------------------------------------------------------------------
# relayer_core: wire protocol, framing, authentication and shared value types
# ---------------------------------------------------------------------------
add_library(relayer_core STATIC
    src/core/protocol.cpp
    src/core/framecodec.cpp
    src/core/auth.cpp
    src/core/messages.cpp
    src/core/platform.cpp)
target_include_directories(relayer_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src/core")
target_link_libraries(relayer_core PUBLIC Qt6::Core Qt6::Network)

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

# ---------------------------------------------------------------------------
# relayer: GUI client
# ---------------------------------------------------------------------------
add_executable(relayer WIN32
    src/gui/main.cpp
    src/gui/mainwindow.cpp
    src/gui/filebrowserwidget.cpp
    src/gui/checkablecombobox.cpp
    src/gui/transferdialog.cpp
    src/gui/mappingwidget.cpp
    src/gui/taskwidget.cpp
    src/client/relay_client.cpp
    src/client/file_service.cpp
    src/client/task_service.cpp)
target_include_directories(relayer PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src/client"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/gui")
target_link_libraries(relayer PRIVATE relayer_core Qt6::Widgets)

# ---------------------------------------------------------------------------
# tests
# ---------------------------------------------------------------------------
enable_testing()
find_package(Qt6 REQUIRED COMPONENTS Test)

add_executable(test_protocol tests/test_protocol.cpp)
target_link_libraries(test_protocol PRIVATE relayer_core Qt6::Test Qt6::Widgets)
add_test(NAME protocol COMMAND test_protocol)

add_executable(test_integration tests/test_integration.cpp
    src/client/relay_client.cpp
    src/client/file_service.cpp
    src/client/task_service.cpp
    src/server/client_session.cpp
    src/server/session_registry.cpp
    src/server/relay_server.cpp)
target_include_directories(test_integration PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src/client"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/server")
target_link_libraries(test_integration PRIVATE relayer_core Qt6::Test Qt6::Widgets)
add_test(NAME integration COMMAND test_integration)
