cmake_minimum_required(VERSION 3.16)
project(steam_frame_mcp_native LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(SF_MOCK_OPENVR "Build the daemon against the mock OpenVR backend" OFF)
option(SF_BUILD_TESTS "Build native unit tests" ON)

set(STEAMVR_ROOT "/opt/steamvr" CACHE PATH "SteamVR install root")
set(STEAMVR_HEADERS_HOST "${STEAMVR_ROOT}/tools/hellovr_vulkan_linux/src/openvr/headers")
set(STEAMVR_LIB_ARM64 "${STEAMVR_ROOT}/bin/linuxarm64/libopenvr_api.so")
set(VENDORED_HEADERS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/openvr")

if(EXISTS "${STEAMVR_HEADERS_HOST}/openvr.h")
  set(OPENVR_INCLUDE_DIR "${STEAMVR_HEADERS_HOST}")
elseif(EXISTS "${VENDORED_HEADERS}/openvr.h")
  set(OPENVR_INCLUDE_DIR "${VENDORED_HEADERS}")
endif()

if(NOT DEFINED SF_MOCK_OPENVR_FORCED)
  if(EXISTS "${STEAMVR_LIB_ARM64}" AND CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|ARM64|arm64")
    set(SF_MOCK_OPENVR OFF)
  elseif(NOT SF_MOCK_OPENVR)
    # Default to mock when the SteamVR ARM64 runtime is absent so CI VMs can build.
    if(NOT EXISTS "${STEAMVR_LIB_ARM64}")
      set(SF_MOCK_OPENVR ON)
    endif()
  endif()
endif()

message(STATUS "SF_MOCK_OPENVR=${SF_MOCK_OPENVR}")
message(STATUS "OPENVR_INCLUDE_DIR=${OPENVR_INCLUDE_DIR}")

set(SF_CORE_SOURCES
  src/sf_json.cpp
  src/sf_spatial.cpp
  src/sf_raster.cpp
  src/sf_png.cpp
  src/sf_overlay_tex.cpp
  src/sf_xcursor.cpp
  src/sf_type.cpp
  src/sf_vrchap.cpp
  src/sf_vr_mock.cpp
  src/sf_scene.cpp
  src/sf_rpc.cpp
  src/scenegraph.cpp
  src/sf_surface.cpp
  src/sf_physics.cpp
)

add_library(sf_core STATIC ${SF_CORE_SOURCES})
target_include_directories(sf_core PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_options(sf_core PRIVATE -Wall -Wextra -Wpedantic)

find_package(ZLIB REQUIRED)
find_package(Threads REQUIRED)
target_link_libraries(sf_core PUBLIC ZLIB::ZLIB Threads::Threads)

add_executable(frame-vr-daemon src/main.cpp)
target_link_libraries(frame-vr-daemon PRIVATE sf_core)
target_include_directories(frame-vr-daemon PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_options(frame-vr-daemon PRIVATE -Wall -Wextra -Wpedantic)

if(SF_MOCK_OPENVR)
  target_compile_definitions(frame-vr-daemon PRIVATE SF_MOCK_OPENVR=1)
  target_sources(frame-vr-daemon PRIVATE src/sf_vr_openvr_stub.cpp)
else()
  if(NOT EXISTS "${STEAMVR_LIB_ARM64}")
    message(FATAL_ERROR "Real OpenVR build requires ${STEAMVR_LIB_ARM64}")
  endif()
  target_sources(frame-vr-daemon PRIVATE src/sf_vr_openvr.cpp)
  target_include_directories(frame-vr-daemon PRIVATE ${OPENVR_INCLUDE_DIR})
  target_link_libraries(frame-vr-daemon PRIVATE ${STEAMVR_LIB_ARM64})
  set_target_properties(frame-vr-daemon PROPERTIES
    BUILD_RPATH "/opt/steamvr/bin/linuxarm64"
    INSTALL_RPATH "/opt/steamvr/bin/linuxarm64")
  target_link_options(frame-vr-daemon PRIVATE "-Wl,-rpath,/opt/steamvr/bin/linuxarm64")
endif()

# Compile-readiness: prove the real OpenVR translation unit builds against headers
# even when the SteamVR runtime is absent (CI / developer VMs).
if(OPENVR_INCLUDE_DIR)
  add_library(sf_openvr_compile_check OBJECT src/sf_vr_openvr.cpp)
  target_include_directories(sf_openvr_compile_check PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${OPENVR_INCLUDE_DIR})
  target_compile_options(sf_openvr_compile_check PRIVATE -Wall -Wextra -Wpedantic)
endif()

find_package(PkgConfig)
if(PkgConfig_FOUND)
  pkg_check_modules(LIBEI libei-1.0)
endif()

find_package(Freetype QUIET)
if(NOT FREETYPE_FOUND AND PkgConfig_FOUND)
  pkg_check_modules(FREETYPE QUIET freetype2)
endif()
if(FREETYPE_FOUND OR FREETYPE_LIBRARIES)
  target_compile_definitions(sf_core PUBLIC SF_HAVE_FREETYPE=1)
  if(TARGET Freetype::Freetype)
    target_link_libraries(sf_core PUBLIC Freetype::Freetype)
  else()
    target_include_directories(sf_core PUBLIC ${FREETYPE_INCLUDE_DIRS})
    target_link_libraries(sf_core PUBLIC ${FREETYPE_LIBRARIES})
  endif()
  message(STATUS "FreeType2 found")
else()
  message(STATUS "FreeType2 not found; text rendering will use the bitmap fallback")
endif()

add_library(sf_ei STATIC ../ei/src/ei_input.cpp)
target_include_directories(sf_ei PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../ei/src)
target_compile_options(sf_ei PRIVATE -Wall -Wextra -Wpedantic)
if(LIBEI_FOUND)
  target_compile_definitions(sf_ei PUBLIC SF_HAVE_LIBEI=1)
  target_include_directories(sf_ei PUBLIC ${LIBEI_INCLUDE_DIRS})
  target_link_libraries(sf_ei PUBLIC ${LIBEI_LIBRARIES})
  message(STATUS "libei found: ${LIBEI_VERSION}")
else()
  message(STATUS "libei not found; frame-ei-input will use dry-run/uinput fallbacks")
endif()

add_executable(frame-ei-input ../ei/src/main.cpp)
target_link_libraries(frame-ei-input PRIVATE sf_ei)
target_compile_options(frame-ei-input PRIVATE -Wall -Wextra -Wpedantic)

if(SF_BUILD_TESTS)
  enable_testing()
  add_executable(sf_native_tests tests/test_native.cpp)
  target_link_libraries(sf_native_tests PRIVATE sf_core sf_ei)
  target_compile_options(sf_native_tests PRIVATE -Wall -Wextra -Wpedantic)
  add_test(NAME sf_native_tests COMMAND sf_native_tests)

  add_executable(sf_rpc_smoke tests/test_rpc_smoke.cpp)
  target_link_libraries(sf_rpc_smoke PRIVATE sf_core)
  add_dependencies(sf_rpc_smoke frame-vr-daemon)
  add_test(NAME sf_rpc_smoke COMMAND sf_rpc_smoke $<TARGET_FILE:frame-vr-daemon>)
endif()

install(TARGETS frame-vr-daemon frame-ei-input RUNTIME DESTINATION bin)
