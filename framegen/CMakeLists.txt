cmake_minimum_required(VERSION 3.28)
project(remoterec-framegen LANGUAGES CXX)

if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "Build the Frame Generation adapter with MSVC for Windows x64")
endif()

set(VFX_SDK_ROOT "" CACHE PATH "Extracted NVIDIA Video Effects SDK 1.3.0 with Frame Generation")
set(feature "${VFX_SDK_ROOT}/features/nvvfxvideoframegeneration")
find_path(core_include nvVideoEffects.h PATHS "${VFX_SDK_ROOT}/include"
  "${VFX_SDK_ROOT}/nvvfx/include" NO_DEFAULT_PATH REQUIRED)
find_library(effects NAMES VideoFX NVVideoEffects
  PATHS "${VFX_SDK_ROOT}/lib" "${VFX_SDK_ROOT}/bin" NO_DEFAULT_PATH REQUIRED)
find_library(images NVCVImage PATHS "${VFX_SDK_ROOT}/lib" "${VFX_SDK_ROOT}/bin" NO_DEFAULT_PATH REQUIRED)
if(NOT EXISTS "${feature}/include/nvVFXVideoFrameGeneration.h")
  message(FATAL_ERROR "Install the nvvfxvideoframegeneration feature in VFX_SDK_ROOT")
endif()

add_library(remoterec-framegen SHARED framegen.cpp)
target_compile_features(remoterec-framegen PRIVATE cxx_std_17)
target_include_directories(remoterec-framegen SYSTEM PRIVATE "${core_include}" "${feature}/include")
set_property(TARGET remoterec-framegen PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
target_link_libraries(remoterec-framegen PRIVATE "${effects}" "${images}")
install(TARGETS remoterec-framegen RUNTIME DESTINATION bin)
