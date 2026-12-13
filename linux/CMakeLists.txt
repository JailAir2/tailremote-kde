cmake_minimum_required(VERSION 3.20)
project(TailRemoteLinux LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

# Reuse shared pure-C11 TailRTC with minimal server-only Mbed TLS 3.6.4
set(TAILRTC_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(TAILRTC_DTLS_SERVER_ONLY ON CACHE BOOL "" FORCE)
if(NOT DEFINED MBEDTLS_INCLUDE_DIR AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../tailrtc/.deps/mbedtls-min/include")
  set(MBEDTLS_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../tailrtc/.deps/mbedtls-min/include" CACHE PATH "" FORCE)
endif()
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../tailrtc" "${CMAKE_CURRENT_BINARY_DIR}/tailrtc")

find_package(PkgConfig REQUIRED)
pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client)
pkg_check_modules(PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3)
pkg_check_modules(SYSTEMD REQUIRED IMPORTED_TARGET libsystemd)

add_library(tailopus STATIC
  "${CMAKE_CURRENT_SOURCE_DIR}/../windows/host/TailOpus.c"
)
target_include_directories(tailopus PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/../windows/host"
)
target_compile_options(tailopus PRIVATE
  $<$<CONFIG:Release>:-Os>
  $<$<NOT:$<CONFIG:Release>>:-O2>
  -ffunction-sections -fdata-sections
  $<$<CONFIG:Release>:-fvisibility=hidden -fno-exceptions -fno-unwind-tables -fno-asynchronous-unwind-tables -fomit-frame-pointer -fno-ident -fmerge-all-constants>
  $<$<AND:$<CONFIG:Release>,$<C_COMPILER_ID:GNU>>:-flto=auto>
)

add_library(tailhttp STATIC
  src/tailhttp.c
)
target_include_directories(tailhttp PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_compile_definitions(tailhttp PRIVATE _GNU_SOURCE)
target_compile_options(tailhttp PRIVATE
  -Wall -Wextra -Werror
  $<$<C_COMPILER_ID:GNU>:-Wno-format-truncation>
  $<$<CONFIG:Release>:-Os -ffunction-sections -fdata-sections -fvisibility=hidden -fno-exceptions -fno-unwind-tables -fno-asynchronous-unwind-tables -fomit-frame-pointer -fno-ident -fmerge-all-constants>
  $<$<AND:$<CONFIG:Release>,$<C_COMPILER_ID:GNU>>:-flto=auto>
)
target_link_options(tailhttp INTERFACE
  $<$<AND:$<CONFIG:Release>,$<C_COMPILER_ID:GNU>>:-flto=auto>
)
target_link_libraries(tailhttp PRIVATE pthread)

# xdg-shell is used by the Hub GUI window. The generated client code is checked
# in, so a Deck build needs no wayland-scanner and no wayland-protocols.
set(TR_WL_PROTOCOLS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/protocols")

set(TR_LINUX_SOURCES
  src/tr_json.c
  src/tr_tailscale.c
  src/tr_transfer.c
  src/tr_wol.c
  src/tr_host.c
  src/tr_outputs.c
  src/tr_portal.c
  src/tr_capture_portal.c
  src/tr_encoder_nvenc.c
  src/tr_encoder_vaapi.c
  src/tr_encoder.c
  src/tr_input_uinput.c
  src/tr_clipboard_wayland.c
  src/tr_drop_kde.c
  src/tr_audio_pipewire.c
  src/tr_omarchy.c
  src/tr_panel_wayland.c
  "${CMAKE_CURRENT_SOURCE_DIR}/../windows/panel/MiniQr.c"
  "${TR_WL_PROTOCOLS_DIR}/xdg-shell-protocol.c"
  src/main.c
)

add_executable(tailremote ${TR_LINUX_SOURCES})
target_include_directories(tailremote PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${TR_WL_PROTOCOLS_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}/../windows/panel"
)
if(NOT DEFINED TAILREMOTE_VERSION)
  set(TAILREMOTE_VERSION "2.0.0")
endif()
target_compile_definitions(tailremote PRIVATE
  TAILREMOTE_VERSION="${TAILREMOTE_VERSION}"
  TAILREMOTE_HAS_VAAPI=1
  TAILREMOTE_HAS_PIPEWIRE=1
  _GNU_SOURCE
)
target_compile_options(tailremote PRIVATE
  -Wall -Wextra -Werror
  $<$<C_COMPILER_ID:GNU>:-Wno-format-truncation>
  $<$<CONFIG:Release>:-Os -ffunction-sections -fdata-sections -fvisibility=hidden -fno-exceptions -fno-unwind-tables -fno-asynchronous-unwind-tables -fomit-frame-pointer -fno-ident -fmerge-all-constants>
  $<$<AND:$<CONFIG:Release>,$<C_COMPILER_ID:GNU>>:-flto=auto>
)

target_link_options(tailremote PRIVATE
  $<$<CONFIG:Release>:-Wl,--gc-sections -Wl,--as-needed -Wl,--build-id=none>
  $<$<AND:$<CONFIG:Release>,$<C_COMPILER_ID:GNU>>:-flto=auto>
)
target_link_libraries(tailremote PRIVATE
  tailrtc
  tailopus
  tailhttp
  PkgConfig::WAYLAND_CLIENT
  PkgConfig::PIPEWIRE
  PkgConfig::SYSTEMD
  dl
  pthread
  m
)

include(CTest)
if(BUILD_TESTING)
  add_executable(test_wol
    tests/test_wol.c
    src/tr_wol.c
    src/tr_json.c
  )
  target_include_directories(test_wol PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
  )
  target_compile_definitions(test_wol PRIVATE _GNU_SOURCE)
  target_compile_options(test_wol PRIVATE
    -Wall -Wextra -Werror
    $<$<C_COMPILER_ID:GNU>:-Wno-format-truncation>
  )
  add_test(NAME test_wol COMMAND test_wol)

  add_executable(tailhttp_test_host
    tests/tailhttp_test_host.c
    src/tr_json.c
  )
  target_include_directories(tailhttp_test_host PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
  )
  target_compile_definitions(tailhttp_test_host PRIVATE _GNU_SOURCE)
  target_compile_options(tailhttp_test_host PRIVATE
    -Wall -Wextra -Werror
    $<$<C_COMPILER_ID:GNU>:-Wno-format-truncation>
  )
  target_link_libraries(tailhttp_test_host PRIVATE
    tailhttp
    pthread
  )

  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_Interpreter_FOUND)
    add_test(
      NAME test_tailhttp_contract
      COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_CURRENT_SOURCE_DIR}/../tests/linux/test_tailhttp_contract.py"
        --host $<TARGET_FILE:tailhttp_test_host>
    )
  endif()
endif()
