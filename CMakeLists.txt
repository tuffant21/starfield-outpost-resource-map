cmake_minimum_required(VERSION 3.24)
project(OutpostResourceMap LANGUAGES C CXX)

# The plugin version is written once, in the VERSION file (a.b.c). It is compiled in as RS_VERSION_MAJOR/MINOR/PATCH (see src/version.h); a change to the file re-runs CMake.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION")
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" RS_VERSION_LINE LIMIT_COUNT 1)
string(STRIP "${RS_VERSION_LINE}" RS_VERSION_LINE)
if(NOT RS_VERSION_LINE MATCHES "^([0-9]+)\\.([0-9]+)\\.([0-9]+)$")
  message(FATAL_ERROR "VERSION must hold one version like 1.2.0, found '${RS_VERSION_LINE}'")
endif()
set(RS_VERSION_MAJOR ${CMAKE_MATCH_1})
set(RS_VERSION_MINOR ${CMAKE_MATCH_2})
set(RS_VERSION_PATCH ${CMAKE_MATCH_3})

set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(DEPS "${CMAKE_CURRENT_SOURCE_DIR}/../deps" CACHE PATH "Folder holding imgui and minhook checkouts")

# Everything except the SFSE entry point; shared by the release plugin and the hot-reload core
set(CORE_SOURCES
  src/beacon.cpp
  src/addr.cpp
  src/log.cpp
  src/camera.cpp
  src/gamepad.cpp
  src/keybinds.cpp
  src/menuui.cpp
  src/osfmenu.cpp
  src/scaleform.cpp
  src/overlay.cpp
  src/planetfilter.cpp
  src/terrainbatch.cpp
  src/settings.cpp
  src/resources.cpp
  src/resources_coords.cpp
  src/biomes.cpp
  src/surfacemap.cpp
  src/depthcap.cpp
  src/vt.c
  ${DEPS}/imgui/imgui.cpp
  ${DEPS}/imgui/imgui_draw.cpp
  ${DEPS}/imgui/imgui_tables.cpp
  ${DEPS}/imgui/imgui_widgets.cpp
  ${DEPS}/imgui/backends/imgui_impl_dx12.cpp
  ${DEPS}/imgui/backends/imgui_impl_win32.cpp
  ${DEPS}/minhook/src/buffer.c
  ${DEPS}/minhook/src/hook.c
  ${DEPS}/minhook/src/trampoline.c
  ${DEPS}/minhook/src/hde/hde64.c
  src/core.cpp
)

option(HOT_RELOAD "Developer build: a permanent stub plus a core DLL that can be rebuilt and reloaded while the game runs" OFF)

# release plugin (single DLL)
add_library(OutpostResourceMap SHARED src/main.cpp ${CORE_SOURCES})
if(HOT_RELOAD)
  set_target_properties(OutpostResourceMap PROPERTIES EXCLUDE_FROM_ALL TRUE)
endif()
set(PLUGIN_TARGETS OutpostResourceMap)   # targets that get the common include/define/link settings

if(HOT_RELOAD)
  add_library(OutpostResourceMapCore SHARED src/core_exports.cpp ${CORE_SOURCES})
  add_library(OutpostResourceMapDev SHARED src/dev/stub.cpp src/log.cpp)
  set(CORE_DLL_PATH "${CMAKE_BINARY_DIR}/Release/OutpostResourceMapCore.dll" CACHE STRING "Path the hot-reload stub loads OutpostResourceMapCore.dll from")
  configure_file(src/dev/core_path.h.in ${CMAKE_BINARY_DIR}/generated/core_path.h @ONLY)
  target_include_directories(OutpostResourceMapDev PRIVATE src ${CMAKE_BINARY_DIR}/generated)
  set_target_properties(OutpostResourceMapDev PROPERTIES OUTPUT_NAME "OutpostResourceMap" PREFIX ""
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/dev" ARCHIVE_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/dev")
  set_target_properties(OutpostResourceMapCore PROPERTIES OUTPUT_NAME "OutpostResourceMapCore" PREFIX "")
  target_compile_definitions(OutpostResourceMapCore PRIVATE RS_DEV_BUILD)   # developer-only extras (the in-game log window); never in the release plugin
  list(APPEND PLUGIN_TARGETS OutpostResourceMapCore OutpostResourceMapDev)
endif()

foreach(T IN LISTS PLUGIN_TARGETS)
  target_include_directories(${T} PRIVATE src ${DEPS}/imgui ${DEPS}/imgui/backends ${DEPS}/minhook/include)
  target_compile_definitions(${T} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS
    RS_VERSION_MAJOR=${RS_VERSION_MAJOR} RS_VERSION_MINOR=${RS_VERSION_MINOR} RS_VERSION_PATCH=${RS_VERSION_PATCH})
  target_link_libraries(${T} PRIVATE d3d12 dxgi d3dcompiler dwmapi)
  target_compile_options(${T} PRIVATE /utf-8 /MP)
endforeach()
set_target_properties(OutpostResourceMap PROPERTIES OUTPUT_NAME "OutpostResourceMap" PREFIX "")
