cmake_minimum_required(VERSION 3.24)
project(OutpostResourceMap LANGUAGES C CXX)

set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(DEPS "${CMAKE_CURRENT_SOURCE_DIR}/../deps" CACHE PATH "Folder holding imgui and minhook checkouts")

add_library(OutpostResourceMap SHARED
  src/main.cpp
  src/addr.cpp
  src/camera.cpp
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
)
target_include_directories(OutpostResourceMap PRIVATE
  src ${DEPS}/imgui ${DEPS}/imgui/backends ${DEPS}/minhook/include)
target_compile_definitions(OutpostResourceMap PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
target_link_libraries(OutpostResourceMap PRIVATE d3d12 dxgi d3dcompiler dwmapi)
set_target_properties(OutpostResourceMap PROPERTIES OUTPUT_NAME "OutpostResourceMap" PREFIX "")
target_compile_options(OutpostResourceMap PRIVATE /utf-8 /MP)
