cmake_minimum_required(VERSION 3.16)
project(atlasium C CXX)

include(ExternalProject)
include(CTest)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIGURATION>")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIGURATION>")

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(CMAKE_BUILD_TYPE STREQUAL "Release")
  set(CMAKE_INTERPROCEDURAL_OPTIMIZATION TRUE)
endif()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(BUILD_SHARED_LIBS OFF)
set(SDL_DYNAMIC_API OFF)
set(SDL_X11_XTEST OFF)
add_subdirectory(external/SDL EXCLUDE_FROM_ALL)

if(APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  set(ATLASIUM_SAVED_CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
  string(APPEND CMAKE_CXX_FLAGS " -Wno-invalid-specialization")
endif()

set(SDLSHADERCROSS_VENDORED ON CACHE BOOL "Use vendored dependencies" FORCE)
set(SDLSHADERCROSS_SPIRVCROSS_SHARED ON CACHE BOOL "Link to shared library variants of dependencies" FORCE)
add_subdirectory(external/SDL_shadercross EXCLUDE_FROM_ALL)
if(DEFINED ATLASIUM_SAVED_CMAKE_CXX_FLAGS)
  set(CMAKE_CXX_FLAGS "${ATLASIUM_SAVED_CMAKE_CXX_FLAGS}")
  unset(ATLASIUM_SAVED_CMAKE_CXX_FLAGS)
endif()

add_subdirectory(external/glm)

set(ENTT_NO_MIXIN ON)
if(CMAKE_BUILD_TYPE STREQUAL "Release")
  set(ENTT_DISABLE_ASSERT ON)
  set(ENTT_NO_EXCEPTION ON)
endif()
add_subdirectory(external/entt)
set(FT_DISABLE_ZLIB ON CACHE BOOL "" FORCE) # freetype then uses its bundled zlib — hermetic
set(FT_DISABLE_BZIP2 ON CACHE BOOL "" FORCE)
set(FT_DISABLE_PNG ON CACHE BOOL "" FORCE)
set(FT_DISABLE_HARFBUZZ ON CACHE BOOL "" FORCE)
set(FT_DISABLE_BROTLI ON CACHE BOOL "" FORCE)
add_subdirectory(external/freetype EXCLUDE_FROM_ALL)
# FreeType 2.13.3 exports Freetype::Freetype only for installed packages;
# RmlUi's dependency check accepts an in-tree ALIAS target.
add_library(Freetype::Freetype ALIAS freetype)

add_subdirectory(external/RmlUi EXCLUDE_FROM_ALL)

if(MSVC)
  set(TURBOJPEG_LIB_NAME "turbojpeg-static.lib")
else()
  set(TURBOJPEG_LIB_NAME "libturbojpeg.a")
endif()

set(LIBJPEG_INSTALL_DIR "${CMAKE_CURRENT_BINARY_DIR}/libjpeg-turbo-install")
set(TURBOJPEG_LIB_PATH "${LIBJPEG_INSTALL_DIR}/lib/${TURBOJPEG_LIB_NAME}")

ExternalProject_Add(
  libjpeg-turbo_ext
  GIT_REPOSITORY "https://github.com/libjpeg-turbo/libjpeg-turbo.git"
  GIT_TAG "c96e93b1f21ac4fb9521d5108cb16917717e4da7"
  BUILD_BYPRODUCTS "${TURBOJPEG_LIB_PATH}"
  CMAKE_ARGS
    -DCMAKE_INSTALL_PREFIX=${LIBJPEG_INSTALL_DIR}
    -DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}
    -DENABLE_SHARED=OFF
    -DENABLE_STATIC=ON
    -DWITH_TURBOJPEG=ON
    -DWITH_SIMD=ON
    -DCMAKE_INSTALL_LIBDIR=lib
)

add_library(TurboJpeg::TurboJpeg STATIC IMPORTED)
set_target_properties(TurboJpeg::TurboJpeg PROPERTIES IMPORTED_LOCATION "${TURBOJPEG_LIB_PATH}")
add_dependencies(TurboJpeg::TurboJpeg libjpeg-turbo_ext)

set(WUFFS_SNAPSHOT_DIR "${CMAKE_CURRENT_BINARY_DIR}/wuffs")
set(WUFFS_SNAPSHOT "${WUFFS_SNAPSHOT_DIR}/wuffs-snapshot.c")
file(
  DOWNLOAD
    "https://raw.githubusercontent.com/google/wuffs/v0.4.0-alpha.10/release/c/wuffs-v0.4.c"
    "${WUFFS_SNAPSHOT}"
  EXPECTED_HASH "SHA256=1f8039ef82911604c063f6ac2ed57254bdb17d742aebdeae06356530d4a0fde7"
)
add_library(atlasium_wuffs STATIC "${WUFFS_SNAPSHOT}")
target_compile_definitions(atlasium_wuffs PRIVATE
  WUFFS_IMPLEMENTATION
  WUFFS_CONFIG__MODULES
  WUFFS_CONFIG__MODULE__BASE
  WUFFS_CONFIG__MODULE__ADLER32
  WUFFS_CONFIG__MODULE__CRC32
  WUFFS_CONFIG__MODULE__DEFLATE
  WUFFS_CONFIG__MODULE__ZLIB
  WUFFS_CONFIG__MODULE__PNG
)

find_package(CURL REQUIRED)
# FindCURL on macOS feeds the SDK's /usr/include to the compiler as an explicit
# -isystem, which lands ahead of libc++ and breaks <cstring>/<cmath> includes.
# The SDK is already an implicit search path, so drop the redundant entry.
set_property(TARGET CURL::libcurl PROPERTY INTERFACE_INCLUDE_DIRECTORIES "")

add_library(atlasium_tile_streaming STATIC
  src/tile_asset_store.cpp
  src/tile_decode_pool.cpp
  src/elevation_streamer.cpp
  src/imagery_streamer.cpp
  src/tile_fetch_pool.cpp
  src/tile_geometry_store.cpp
  src/tile_lod_selector.cpp
  src/tile_render_resolver.cpp
  src/tile_manager.cpp
)
add_dependencies(atlasium_tile_streaming libjpeg-turbo_ext)
target_include_directories(atlasium_tile_streaming
  PUBLIC "src"
  PRIVATE "${LIBJPEG_INSTALL_DIR}/include"
  PRIVATE "${WUFFS_SNAPSHOT_DIR}"
)
target_link_libraries(atlasium_tile_streaming PUBLIC
  glm
  SDL3::SDL3-static
  EnTT
  TurboJpeg::TurboJpeg
  CURL::libcurl
)
target_compile_definitions(atlasium_tile_streaming PUBLIC GLM_ENABLE_EXPERIMENTAL)
target_link_libraries(atlasium_tile_streaming PRIVATE atlasium_wuffs)

add_executable(atlasium
  src/main.cpp
  src/app.cpp
  src/gpu/renderer.cpp
  src/ui_overlay.cpp
  src/ui_render_interface.cpp
  external/RmlUi/Backends/RmlUi_Platform_SDL.cpp
)
target_compile_definitions(atlasium PRIVATE
  RMLUI_SDL_VERSION_MAJOR=3
  ATLASIUM_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
  $<$<CONFIG:Debug>:DEBUG>
  $<$<CONFIG:Release>:NDEBUG>
)
target_compile_options(atlasium PRIVATE
  $<$<CONFIG:Release>:-O3 -march=native -g -fno-omit-frame-pointer>
)
target_include_directories(atlasium PRIVATE external/RmlUi/Backends)
target_link_libraries(atlasium PRIVATE
  atlasium_tile_streaming
  SDL3_shadercross::SDL3_shadercross
  RmlUi::Core
)

option(ATLASIUM_TSAN "Build with ThreadSanitizer" OFF)
if(ATLASIUM_TSAN)
  target_compile_options(atlasium PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
  target_compile_options(atlasium_tile_streaming PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
  target_link_options(atlasium PRIVATE -fsanitize=thread)
endif()

if(BUILD_TESTING)
  add_executable(atlasium_tile_loading_tests
    tests/camera_tests.cpp
    tests/elevation_streamer_tests.cpp
    tests/flyby_tests.cpp
    tests/terrain_geometry_tests.cpp
    tests/tile_io_tests.cpp
    tests/tile_loading_tests_main.cpp
    tests/tile_policy_tests.cpp
  )
  target_compile_definitions(atlasium_tile_loading_tests PRIVATE
    ATLASIUM_TEST_TILE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}/content/tiles/eskisehir"
    ATLASIUM_TEST_ELEVATION_ROOT="${CMAKE_CURRENT_SOURCE_DIR}/content/tiles/eskisehir_terrarium"
  )
  target_include_directories(atlasium_tile_loading_tests PRIVATE "${LIBJPEG_INSTALL_DIR}/include")
  target_link_libraries(atlasium_tile_loading_tests PRIVATE atlasium_tile_streaming)
  if(ATLASIUM_TSAN)
    target_link_options(atlasium_tile_loading_tests PRIVATE -fsanitize=thread)
  endif()
  add_test(NAME tile_loading_policy COMMAND atlasium_tile_loading_tests)
  set_tests_properties(tile_loading_policy PROPERTIES TIMEOUT 60)
endif()
