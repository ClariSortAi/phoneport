configure_file(version.h.in "${CMAKE_CURRENT_BINARY_DIR}/generated/version.h" @ONLY)
configure_file(build_config.h.in "${CMAKE_CURRENT_BINARY_DIR}/generated/build_config.h" @ONLY)

set(AIRWINDOWS_SOURCES
  main.cpp
  airplay_server.cpp
  video_pipeline.cpp
  frame_server.cpp
  audio_pipeline.cpp
  settings.cpp
  log.cpp
  crash.cpp
  ui.cpp
  guide.cpp
  capture.cpp
  recorder.cpp
  native_control.cpp
  license_state.cpp
  store_license.cpp
  package_info.cpp
  bluetooth_check.cpp
  network_check.cpp
  notification_server.cpp
  notification_panel.cpp
  ../../native-ble-prototype/native_hid_backend.cpp
  ../../native-ble-prototype/ancs_client.cpp
  app.rc
  app.manifest)

# SDK19041 C++/WinRT async headers rely on legacy template lookup under VS2019.
# Match the physically qualified bench compiler mode for this source only.
set_source_files_properties(../../native-ble-prototype/native_hid_backend.cpp ../../native-ble-prototype/ancs_client.cpp store_license.cpp package_info.cpp bluetooth_check.cpp PROPERTIES COMPILE_OPTIONS /permissive)

foreach(APP_TARGET AirWindows AirWindowsNative)
add_executable(${APP_TARGET} WIN32 ${AIRWINDOWS_SOURCES})

target_include_directories(${APP_TARGET} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated" "${CMAKE_CURRENT_SOURCE_DIR}/../../native-ble-prototype")
target_compile_definitions(${APP_TARGET} PRIVATE
  UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS _WINSOCK_DEPRECATED_NO_WARNINGS)
target_compile_options(${APP_TARGET} PRIVATE /W4 /permissive- /utf-8 /wd5105)
target_link_libraries(${APP_TARGET} PRIVATE
  uxplay_core ffmpeg
  d3d11 dxgi dxguid d3dcompiler ole32 oleaut32 userenv avrt user32 gdi32 shell32 comctl32 iphlpapi ws2_32 advapi32 dbghelp normaliz
  gdiplus dwmapi windowscodecs mfplat mfreadwrite mfuuid propsys delayimp windowsapp)
# Windows N editions have no Media Foundation until the Media Feature Pack is
# installed. Loading it on first use lets the receiver start there; recording
# then says what is missing instead of the program failing to launch.
target_link_options(${APP_TARGET} PRIVATE /DELAYLOAD:mfplat.dll /DELAYLOAD:mfreadwrite.dll)

set_target_properties(${APP_TARGET} PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
endforeach()
# The shipped receiver. The target keeps its name, so `build.ps1 -Target AirWindowsNative`
# still works; the file it writes is PhonePort.exe (and PhonePort.pdb). The AirWindows
# target is the older name of the same program, built for history and shipped by nothing.
set_target_properties(AirWindowsNative PROPERTIES OUTPUT_NAME PhonePort)

add_executable(ControlPolicyCheck EXCLUDE_FROM_ALL ../tests/control_policy_check.cpp)
target_include_directories(ControlPolicyCheck PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/../../native-ble-prototype")
set_target_properties(ControlPolicyCheck PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

# The check compiles mdnsd_win.c into itself with the adapter list scripted, so it
# needs the same headers and prelude as uxplay_core but none of its objects.
add_executable(MdnsRefreshCheck EXCLUDE_FROM_ALL ../tests/mdns_refresh_check.c)
target_include_directories(MdnsRefreshCheck PRIVATE
  "${UXPLAY_DIR}/lib" "${UXPLAY_DIR}/lib/mdnsd" "${CMAKE_SOURCE_DIR}/compat/msvc")
target_compile_definitions(MdnsRefreshCheck PRIVATE WIN32 _CRT_SECURE_NO_WARNINGS _WINSOCK_DEPRECATED_NO_WARNINGS)
target_compile_options(MdnsRefreshCheck PRIVATE /FImsvc_prelude.h /W3 /we4013 /wd4244 /wd4267 /wd4018 /wd4996 /wd5105)
target_link_libraries(MdnsRefreshCheck PRIVATE ws2_32 iphlpapi)
set_target_properties(MdnsRefreshCheck PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

# Exercise the receiver's clock setup and UxPlay's UDP receive path on loopback.
add_executable(AirPlayTimingCheck EXCLUDE_FROM_ALL ../tests/airplay_timing_check.cpp airplay_server.cpp log.cpp)
target_include_directories(AirPlayTimingCheck PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(AirPlayTimingCheck PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
target_compile_options(AirPlayTimingCheck PRIVATE /W4 /permissive- /utf-8 /wd5105)
target_link_libraries(AirPlayTimingCheck PRIVATE uxplay_core)
set_target_properties(AirPlayTimingCheck PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

# Records generated pictures and a tone, then reads the files back. It needs the
# Windows H.264 encoder and runs in real time, so CI does not run it.
add_executable(RecorderCheck EXCLUDE_FROM_ALL ../tests/recorder_check.cpp recorder.cpp)
target_include_directories(RecorderCheck PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(RecorderCheck PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(RecorderCheck PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(RecorderCheck PRIVATE mfplat mfreadwrite mfuuid ole32 propsys)
set_target_properties(RecorderCheck PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

# What a Microsoft Store license answer means (trial days, inactive, fail-open)
# and the --selftest-license parser. No Store call, no window.
add_executable(LicenseCheck EXCLUDE_FROM_ALL ../tests/license_check.cpp license_state.cpp)
target_include_directories(LicenseCheck PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_options(LicenseCheck PRIVATE /W4 /permissive- /utf-8)
set_target_properties(LicenseCheck PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

add_executable(FrameServerCheck EXCLUDE_FROM_ALL ../tests/frame_server_check.cpp frame_server.cpp log.cpp)
target_include_directories(FrameServerCheck PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(FrameServerCheck PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
target_link_libraries(FrameServerCheck PRIVATE ffmpeg advapi32)
set_target_properties(FrameServerCheck PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

# The local notification pipe on a real pipe in its own process, with a sample store.
# No Bluetooth, no window. CI runs it.
add_executable(NotificationServerCheck EXCLUDE_FROM_ALL ../tests/notification_server_check.cpp notification_server.cpp log.cpp)
target_include_directories(NotificationServerCheck PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/../../native-ble-prototype")
target_compile_definitions(NotificationServerCheck PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
target_compile_options(NotificationServerCheck PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(NotificationServerCheck PRIVATE advapi32)
set_target_properties(NotificationServerCheck PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
