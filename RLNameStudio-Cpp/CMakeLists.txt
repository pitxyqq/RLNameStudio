cmake_minimum_required(VERSION 3.24)
cmake_policy(SET CMP0091 NEW)
project(RLNameStudioCpp VERSION 2.7.2 LANGUAGES CXX)

if(NOT WIN32)
  message(FATAL_ERROR "RL Name Studio C++ is a Windows-only application. Build it on Windows with Visual Studio 2022/2026 and vcpkg.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

find_package(OpenSSL REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(unofficial-webview2 CONFIG REQUIRED)

file(TO_CMAKE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/src/ui.html" APP_UI_HTML_PATH)
file(TO_CMAKE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/assets/app.ico" APP_ICON_PATH)
set(APP_WEBVIEW_INSTALLER_PATH "${CMAKE_CURRENT_BINARY_DIR}/WebView2Setup.exe")
if(NOT EXISTS "${APP_WEBVIEW_INSTALLER_PATH}")
  message(FATAL_ERROR "Embedded WebView2 installer is missing. Run build.bat to download and verify it.")
endif()
file(TO_CMAKE_PATH "${APP_WEBVIEW_INSTALLER_PATH}" APP_WEBVIEW_INSTALLER_PATH)
configure_file(src/app.rc.in "${CMAKE_CURRENT_BINARY_DIR}/app.rc" @ONLY)

set(APP_EMBEDDED_RESOURCE_STAMP "${CMAKE_CURRENT_BINARY_DIR}/embedded_resources.stamp")
add_custom_command(
  OUTPUT "${APP_EMBEDDED_RESOURCE_STAMP}"
  COMMAND "${CMAKE_COMMAND}" -E touch "${CMAKE_CURRENT_BINARY_DIR}/app.rc"
  COMMAND "${CMAKE_COMMAND}" -E touch "${APP_EMBEDDED_RESOURCE_STAMP}"
  DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ui.html"
    "${CMAKE_CURRENT_SOURCE_DIR}/assets/app.ico"
    "${APP_WEBVIEW_INSTALLER_PATH}"
  VERBATIM
)
add_custom_target(RLNameStudioEmbeddedResources DEPENDS "${APP_EMBEDDED_RESOURCE_STAMP}")

add_executable(RLNameStudio WIN32
  "${CMAKE_CURRENT_BINARY_DIR}/app.rc"
  src/main.cpp
  src/app_util.cpp
  src/cert_manager.cpp
  src/win_proxy_settings.cpp
  src/proxy_server.cpp
  src/net_blip.cpp
  src/store_launcher.cpp
  src/profile_rewrite.cpp
  src/proxy_guard.cpp
  src/game_deadzones.cpp
  src/game_library.cpp
  src/self_update.cpp
  src/game_controllers.cpp
  src/update_checker.cpp
)

add_dependencies(RLNameStudio RLNameStudioEmbeddedResources)
target_include_directories(RLNameStudio PRIVATE src)
target_compile_definitions(RLNameStudio PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00 RLNAME_STUDIO_VERSION="${PROJECT_VERSION}")
target_link_libraries(RLNameStudio PRIVATE
  OpenSSL::SSL OpenSSL::Crypto nlohmann_json::nlohmann_json unofficial::webview2::webview2
  ws2_32 iphlpapi crypt32 advapi32 wininet winhttp user32 gdi32 shell32 ole32 wintrust comdlg32 xinput cfgmgr32 bthprops hid
)

if(MSVC)
  target_compile_options(RLNameStudio PRIVATE /W4 /permissive- /EHsc /utf-8)
endif()

option(RLNS_BUILD_TESTS "Build the tests" OFF)
if(RLNS_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
