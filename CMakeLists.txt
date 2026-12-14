cmake_minimum_required(VERSION 3.24)
project(OutpostResourceMap LANGUAGES C CXX)

set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(DEPS "${CMAKE_CURRENT_SOURCE_DIR}/../deps" CACHE PATH "Folder holding imgui and minhook checkouts")

# Everything except the SFSE entry point; shared by the release plugin and the hot-reload core
set(CORE_SOURCES
  src/addr.cpp
  src/camera.cpp
  src/gamepad.cpp
  src/keybinds.cpp
  src/menuui.cpp
  src/inputprobe.cpp
  src/scaleform.cpp
  src/overlay.cpp
  src/resources.cpp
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
  add_library(OutpostResourceMapDev SHARED src/dev/stub.cpp)
  set(CORE_DLL_PATH "${CMAKE_BINARY_DIR}/Release/OutpostResourceMapCore.dll")
  configure_file(src/dev/core_path.h.in ${CMAKE_BINARY_DIR}/generated/core_path.h @ONLY)
  target_include_directories(OutpostResourceMapDev PRIVATE src ${CMAKE_BINARY_DIR}/generated)
  set_target_properties(OutpostResourceMapDev PROPERTIES OUTPUT_NAME "OutpostResourceMap" PREFIX ""
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/dev" ARCHIVE_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/dev")
  set_target_properties(OutpostResourceMapCore PROPERTIES OUTPUT_NAME "OutpostResourceMapCore" PREFIX "")
  target_compile_definitions(OutpostResourceMapCore PRIVATE ORM_DEV_PROBE)   # input-device diagnostics (src/inputprobe.cpp) only in the developer build
  list(APPEND PLUGIN_TARGETS OutpostResourceMapCore OutpostResourceMapDev)
endif()

foreach(T IN LISTS PLUGIN_TARGETS)
  target_include_directories(${T} PRIVATE src ${DEPS}/imgui ${DEPS}/imgui/backends ${DEPS}/minhook/include)
  target_compile_definitions(${T} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
  target_link_libraries(${T} PRIVATE d3d12 dxgi d3dcompiler dwmapi)
  target_compile_options(${T} PRIVATE /utf-8 /MP)
endforeach()
set_target_properties(OutpostResourceMap PROPERTIES OUTPUT_NAME "OutpostResourceMap" PREFIX "")
