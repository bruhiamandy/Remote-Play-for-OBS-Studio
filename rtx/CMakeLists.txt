cmake_minimum_required(VERSION 3.28)
project(remoterec-vsr LANGUAGES CXX)

if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "Build the RTX adapter with MSVC for Windows x64")
endif()

set(RTX_VIDEO_SDK "" CACHE PATH "Extracted NVIDIA RTX Video SDK 1.1.0")
if(NOT EXISTS "${RTX_VIDEO_SDK}/include/nvsdk_ngx_helpers_vsr.h")
  message(FATAL_ERROR "Set RTX_VIDEO_SDK to the extracted official NVIDIA RTX Video SDK 1.1.0")
endif()
file(STRINGS "${RTX_VIDEO_SDK}/include/nvsdk_ngx_defs.h" sdk_version
  REGEX "^#define NVSDK_NGX_VERSION_API_MACRO 0x0000015 ")
if(NOT sdk_version)
  message(FATAL_ERROR "The RTX adapter is pinned to NVIDIA RTX Video SDK 1.1.0")
endif()

add_library(remoterec-vsr SHARED vsr.cpp)
target_compile_features(remoterec-vsr PRIVATE cxx_std_17)
target_compile_definitions(remoterec-vsr PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(remoterec-vsr SYSTEM PRIVATE "${RTX_VIDEO_SDK}/include")
set_property(TARGET remoterec-vsr PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
target_link_libraries(remoterec-vsr PRIVATE
  "${RTX_VIDEO_SDK}/lib/Windows/x64/nvsdk_ngx_s.lib" d3d11 dxgi shlwapi version ole32)

add_executable(vsr-smoke smoke.cpp)
target_compile_features(vsr-smoke PRIVATE cxx_std_17)
set_property(TARGET vsr-smoke PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
