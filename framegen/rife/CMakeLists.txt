cmake_minimum_required(VERSION 3.28)
project(remoterec-rife LANGUAGES CXX)

if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "Build the RIFE adapter with MSVC for Windows x64")
endif()

set(RIFE_SOURCE "" CACHE PATH "RIFE ncnn Vulkan source directory")
find_package(ncnn 20250916 EXACT CONFIG REQUIRED)
set(upstream "${RIFE_SOURCE}/src")
file(GLOB shaders CONFIGURE_DEPENDS "${upstream}/*.comp")
foreach(shader IN LISTS shaders)
  get_filename_component(name "${shader}" NAME)
  add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${name}.hex.h"
    COMMAND "${CMAKE_COMMAND}" "-DSHADER_SRC=${shader}"
      "-DSHADER_COMP_HEADER=${CMAKE_CURRENT_BINARY_DIR}/${name}.hex.h"
      -P "${upstream}/generate_shader_comp_header.cmake"
    DEPENDS "${shader}" "${upstream}/generate_shader_comp_header.cmake" VERBATIM)
  list(APPEND shader_headers "${CMAKE_CURRENT_BINARY_DIR}/${name}.hex.h")
endforeach()

# The 2025 ncnn Vulkan backend uses only pack1 and pack4 shaders.
file(READ "${upstream}/warp.cpp" warp_source)
string(REPLACE "if (opt.use_shader_pack8)" "if (false)" warp_source "${warp_source}")
file(CONFIGURE OUTPUT warp.cpp CONTENT "${warp_source}" @ONLY)

# Pass model load failures back to the plugin so it can keep showing original frames.
file(READ "${upstream}/rife.cpp" rife_source)
string(FIND "${rife_source}" "#if _WIN32\nstatic void load_param_model" load_start)
string(FIND "${rife_source}" "\n#else\nstatic void load_param_model" load_end)
if(load_start LESS 0 OR load_end LESS load_start)
  message(FATAL_ERROR "Unexpected RIFE model loader")
endif()
string(SUBSTRING "${rife_source}" 0 ${load_start} before_load)
string(SUBSTRING "${rife_source}" ${load_end} -1 after_load)
set(windows_loader [=[
#if _WIN32
static int load_param_model(ncnn::Net& net, const std::wstring& modeldir, const wchar_t* name)
{
    const auto path = modeldir + L"/" + name;
    FILE* param = _wfopen((path + L".param").c_str(), L"rb");
    if (!param) return -1;
    const int result = net.load_param(param);
    fclose(param);
    if (result) return result;
    FILE* model = _wfopen((path + L".bin").c_str(), L"rb");
    if (!model) return -1;
    const int loaded = net.load_model(model);
    fclose(model);
    return loaded;
}
]=])
string(REPLACE "    load_param_model(flownet, modeldir, L\"flownet\");"
  "    if (load_param_model(flownet, modeldir, L\"flownet\") != 0) return -1;" after_load "${after_load}")
file(CONFIGURE OUTPUT rife.cpp CONTENT "${before_load}${windows_loader}${after_load}" @ONLY)

add_library(remoterec-rife SHARED adapter.cpp
  "${CMAKE_CURRENT_BINARY_DIR}/rife.cpp" "${CMAKE_CURRENT_BINARY_DIR}/warp.cpp" ${shader_headers})
target_compile_features(remoterec-rife PRIVATE cxx_std_17)
target_compile_definitions(remoterec-rife PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(remoterec-rife PRIVATE "${upstream}" "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(remoterec-rife PRIVATE ncnn)

install(TARGETS remoterec-rife RUNTIME DESTINATION framegen)
install(FILES "${RIFE_SOURCE}/models/rife-v4/flownet.bin" "${RIFE_SOURCE}/models/rife-v4/flownet.param"
  DESTINATION framegen/rife-v4)
install(FILES "${RIFE_SOURCE}/LICENSE" DESTINATION licenses RENAME RIFE-ncnn-vulkan-LICENSE.txt)
