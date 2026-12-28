# Each group is its own process so CTest can run them side by side.
add_executable(rlns_tests
  tests.cpp
  ../src/cert_manager.cpp
  ../src/proxy_server.cpp
  ../src/win_proxy_settings.cpp
  ../src/store_launcher.cpp
  ../src/profile_rewrite.cpp
  ../src/proxy_guard.cpp
  ../src/game_deadzones.cpp
  ../src/game_library.cpp
  ../src/self_update.cpp
  ../src/game_controllers.cpp
)
target_include_directories(rlns_tests PRIVATE ../src)
target_compile_definitions(rlns_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00
  "RLNS_INTERNET_SETTINGS_KEY=L\"Software\\\\RLNameStudioTests\\\\Internet Settings\""
  RLNS_NO_WININET_NOTIFY
  RLNS_DEFAULT_PROXY_PORT=28080
)
target_link_libraries(rlns_tests PRIVATE
  OpenSSL::SSL OpenSSL::Crypto nlohmann_json::nlohmann_json
  ws2_32 iphlpapi crypt32 advapi32 wininet winhttp user32 shell32 ole32 cfgmgr32 bthprops
)
if(MSVC)
  target_compile_options(rlns_tests PRIVATE /W4 /permissive- /EHsc /utf-8)
endif()

# The proxy decides by process name, so one group runs from a copy with the game's name.
# The other copy plays a game launcher.
add_custom_command(TARGET rlns_tests POST_BUILD
  COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:rlns_tests>/as-game"
  COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:rlns_tests>" "$<TARGET_FILE_DIR:rlns_tests>/as-game/RocketLeague.exe"
  COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:rlns_tests>" "$<TARGET_FILE_DIR:rlns_tests>/as-game/RLNSTestLauncher.exe"
  VERBATIM
)
foreach(group certificates key-storage settings routing privacy launcher names guard deadzones controllers library update)
  add_test(NAME ${group} COMMAND rlns_tests ${group})
  set_tests_properties(${group} PROPERTIES TIMEOUT 60)
endforeach()
# Both use the same private registry key.
set_tests_properties(settings guard PROPERTIES RESOURCE_LOCK registry)
add_test(NAME game-inspection COMMAND "$<TARGET_FILE_DIR:rlns_tests>/as-game/RocketLeague.exe" game-inspection)
set_tests_properties(game-inspection PROPERTIES TIMEOUT 60)
