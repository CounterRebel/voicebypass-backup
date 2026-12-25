cmake_minimum_required(VERSION 3.20)
cmake_policy(SET CMP0091 NEW)
project(voicebypass CXX C)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_library(voicebypass SHARED
    src/core.cpp src/d3d_overlay.cpp src/proxy.cpp
    third_party/MinHook/src/hook.c
    third_party/MinHook/src/buffer.c
    third_party/MinHook/src/trampoline.c
    third_party/MinHook/src/hde/hde64.c
    version.def)
target_include_directories(voicebypass PRIVATE third_party/MinHook/include third_party/MinHook/src)
target_compile_definitions(voicebypass PRIVATE _WIN32_WINNT=0x0601 _CRT_SECURE_NO_WARNINGS)
target_link_libraries(voicebypass PRIVATE d3d11 dxgi)
set_target_properties(voicebypass PROPERTIES OUTPUT_NAME version PREFIX "")

add_executable(voice_login tools/voice_login.cpp)
target_link_libraries(voice_login PRIVATE ws2_32 winhttp crypt32 bcrypt)
add_executable(voice_client_gui_installer WIN32
    tools/voice_client_gui_installer.cpp tools/voice_client_gui_installer_manifest.rc)
target_compile_definitions(voice_client_gui_installer PRIVATE UNICODE _UNICODE)
if(MSVC)
    target_link_options(voice_client_gui_installer PRIVATE /MANIFEST:NO)
endif()
set_target_properties(voice_client_gui_installer PROPERTIES OUTPUT_NAME UT4VoiceClient-GUI-Installer)
add_executable(relay_server relay/server.cpp)
add_executable(ticket_service ticket_service/main.cpp)

enable_testing()
add_executable(ticket_service_config_test ticket_service/config_test.cpp)
target_link_libraries(ticket_service_config_test PRIVATE crypt32)
add_test(NAME ticket_service_config_test COMMAND ticket_service_config_test)
add_test(NAME proxy_no_probe_test COMMAND ${CMAKE_COMMAND}
    "-DPROXY_FILE=$<TARGET_FILE:voicebypass>" "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_proxy_no_probe.cmake")
add_executable(local_team_state_test src/local_team_state_test.cpp)
add_test(NAME local_team_state_test COMMAND local_team_state_test)
add_executable(relay_protocol_test relay/protocol_test.cpp)
add_test(NAME relay_protocol_test COMMAND relay_protocol_test)
add_executable(verified_routing_test relay/verified_routing_test.cpp)
target_link_libraries(verified_routing_test PRIVATE bcrypt)
add_test(NAME verified_routing_test COMMAND verified_routing_test)
add_executable(observer_snapshot_test relay/observer_snapshot_test.cpp)
target_link_libraries(observer_snapshot_test PRIVATE bcrypt)
add_test(NAME observer_snapshot_test COMMAND observer_snapshot_test)
add_executable(observer_transport_test relay/observer_transport_test.cpp)
target_compile_definitions(observer_transport_test PRIVATE VOICE_RELAY_TESTING)
target_link_libraries(observer_transport_test PRIVATE ws2_32 bcrypt crypt32)
add_test(NAME observer_transport_test COMMAND observer_transport_test)
add_executable(verified_wire_test relay/verified_wire_test.cpp)
target_compile_definitions(verified_wire_test PRIVATE VOICE_RELAY_TESTING)
target_link_libraries(verified_wire_test PRIVATE ws2_32 bcrypt crypt32)
add_test(NAME verified_wire_test COMMAND verified_wire_test)
add_executable(voice_login_test tools/voice_login_test.cpp)
target_link_libraries(voice_login_test PRIVATE ws2_32 winhttp crypt32 bcrypt)
add_test(NAME voice_login_test COMMAND voice_login_test)
