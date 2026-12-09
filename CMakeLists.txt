cmake_minimum_required(VERSION 3.28...3.31)

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/common/bootstrap.cmake" NO_POLICY_SCOPE)

if(APPLE)
  project(${_name} VERSION ${_version} LANGUAGES C OBJC)
else()
  project(${_name} VERSION ${_version} LANGUAGES C)
endif()

option(ENABLE_FRONTEND_API "Use obs-frontend-api for UI functionality" OFF)
option(ENABLE_QT "Use Qt functionality" OFF)

include(compilerconfig)
include(defaults)
include(helpers)

add_library(${CMAKE_PROJECT_NAME} MODULE)

find_package(libobs REQUIRED)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE OBS::libobs)

target_sources(
  ${CMAKE_PROJECT_NAME}
  PRIVATE src/plugin-main.c
          src/nvidia-superresolution-filter.c
          src/scale-utils.h)

if(WIN32)
  target_sources(
    ${CMAKE_PROJECT_NAME}
    PRIVATE src/d3d11-vsr.c
            src/d3d11-vsr.h
            src/nv-sdk-proxy.c
            src/rtx-superresolution.def)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE d3d11 dxgi dxguid version)
elseif(APPLE)
  target_sources(
    ${CMAKE_PROJECT_NAME}
    PRIVATE src/mac/metalfx-scaler.h
            src/mac/metalfx-scaler.m)
  set_source_files_properties(src/mac/metalfx-scaler.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc;-Wno-deprecated-declarations")
  target_link_libraries(
    ${CMAKE_PROJECT_NAME}
    PRIVATE "-framework Foundation"
            "-framework Metal"
            "-framework MetalFX"
            "-framework IOSurface"
            "-framework OpenGL")
endif()

set_target_properties_plugin(${CMAKE_PROJECT_NAME} PROPERTIES OUTPUT_NAME ${_name})
