cmake_minimum_required(VERSION 3.28)
project(obs-ps5-remoteplay VERSION 0.1.0 LANGUAGES C CXX)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8 OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|x86_64)$")
  message(FATAL_ERROR "The plugin targets Windows x64")
endif()

set(OBS_ROOT "C:/Program Files/obs-studio" CACHE PATH "OBS Studio 33.0.3 installation")
set(OBS_SOURCE "${PROJECT_SOURCE_DIR}/.deps/obs" CACHE PATH "OBS Studio 33.0.3 sources")
set(FFMPEG_ROOT "${PROJECT_SOURCE_DIR}/.deps/obs-sdk" CACHE PATH "OBS 33.0.3 dependency SDK")
set(CHIAKI_SOURCE "${PROJECT_SOURCE_DIR}/.deps/chiaki" CACHE PATH "Chiaki-ng v1.10.1 sources")

foreach(file IN ITEMS "${OBS_SOURCE}/libobs/obs-module.h" "${OBS_ROOT}/bin/64bit/obs.dll"
                      "${FFMPEG_ROOT}/include/libavcodec/avcodec.h" "${CHIAKI_SOURCE}/CMakeLists.txt")
  if(NOT EXISTS "${file}")
    message(FATAL_ERROR "Missing build dependency: ${file}")
  endif()
endforeach()

# Keep the plugin entry points and module layout from the OBS plugin template.
# Link to the installed OBS binaries and build only the Chiaki-ng core.
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
set(OBS_RELEASE_CANDIDATE 0)
set(OBS_BETA 0)
configure_file("${OBS_SOURCE}/libobs/obsconfig.h.in" "${CMAKE_CURRENT_BINARY_DIR}/obsconfig.h")
list(PREPEND CMAKE_PREFIX_PATH "${FFMPEG_ROOT}")
foreach(feature IN ITEMS TESTS CLI GUI STEAM_SHORTCUT STEAMDECK_NATIVE SETSU SPEEX PI_DECODER)
  set(CHIAKI_ENABLE_${feature} OFF CACHE STRING "" FORCE)
endforeach()
set(CHIAKI_ENABLE_FFMPEG_DECODER ON CACHE STRING "" FORCE)
set(CHIAKI_USE_SYSTEM_JERASURE OFF CACHE STRING "" FORCE)
set(CHIAKI_USE_SYSTEM_NANOPB OFF CACHE STRING "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
# Chiaki's PSN transport requires HTTPS and WebSockets. Avoid bringing optional
# curl crypto/compression DLLs into OBS's process.
foreach(feature IN ITEMS CURL_ZLIB USE_NGHTTP2 USE_LIBIDN2 CURL_USE_LIBPSL CURL_USE_LIBSSH2)
  set(${feature} OFF CACHE BOOL "" FORCE)
endforeach()
add_subdirectory("${CHIAKI_SOURCE}" chiaki EXCLUDE_FROM_ALL)

# Reuse the pinned Chiaki-ng Remote Play OAuth client values without vendoring its Qt UI.
file(STRINGS "${CHIAKI_SOURCE}/gui/include/psnaccountid.h" psn_client_values REGEX "static QString CLIENT_(ID|SECRET) = ")
list(GET psn_client_values 0 psn_id_line)
list(GET psn_client_values 1 psn_client_line)
string(REGEX MATCH "\"([^\"]+)\"" psn_id "${psn_id_line}")
set(psn_id "${CMAKE_MATCH_1}")
string(REGEX MATCH "\"([^\"]+)\"" psn_client "${psn_client_line}")
set(psn_client "${CMAKE_MATCH_1}")
configure_file(cmake/psn-client.h.in psn-client.h @ONLY)

add_library(obs-ps5-remoteplay MODULE src/plugin.cpp src/session.cpp src/media.cpp
  src/obs-profile.cpp src/recorder.cpp src/vsr.cpp src/psn.cpp src/prompt.rc)
set_target_properties(obs-ps5-remoteplay PROPERTIES PREFIX "")
target_compile_features(obs-ps5-remoteplay PRIVATE cxx_std_20)
target_compile_definitions(obs-ps5-remoteplay PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(obs-ps5-remoteplay SYSTEM PRIVATE
  "${OBS_SOURCE}/libobs" "${OBS_SOURCE}/frontend/api" "${CMAKE_CURRENT_BINARY_DIR}" "${FFMPEG_ROOT}/include")
target_link_libraries(obs-ps5-remoteplay PRIVATE chiaki-lib
  "${OBS_ROOT}/bin/64bit/obs.dll" "${OBS_ROOT}/bin/64bit/obs-frontend-api.dll"
  "${FFMPEG_ROOT}/lib/avcodec.lib" "${FFMPEG_ROOT}/lib/avutil.lib" "${FFMPEG_ROOT}/lib/swscale.lib" "${FFMPEG_ROOT}/lib/avformat.lib"
  shell32 crypt32 ws2_32)
if(MINGW)
  target_compile_options(obs-ps5-remoteplay PRIVATE -Wall -Wextra -Wpedantic)
  target_link_options(obs-ps5-remoteplay PRIVATE -static-libgcc -static-libstdc++)
endif()

set(plugin_dir "plugins/obs-ps5-remoteplay")
install(TARGETS obs-ps5-remoteplay RUNTIME DESTINATION "${plugin_dir}" LIBRARY DESTINATION "${plugin_dir}")
install(CODE "file(MAKE_DIRECTORY \"\${CMAKE_INSTALL_PREFIX}/${plugin_dir}/data\")")
if(MINGW)
  get_filename_component(mingw_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
  set(plugin_runtime
    "${mingw_bin}/libwinpthread-1.dll"
    "${mingw_bin}/libcrypto-4-x64.dll"
    "${mingw_bin}/libevent-7.dll"
    "${mingw_bin}/libjson-c-5.dll"
    "${mingw_bin}/libminiupnpc.dll"
    "${mingw_bin}/libopus-0.dll")
  install(FILES ${plugin_runtime} DESTINATION "${plugin_dir}")
endif()

include(CTest)
if(BUILD_TESTING)
  file(COPY ${plugin_runtime} DESTINATION "${CMAKE_CURRENT_BINARY_DIR}")
  add_executable(remote-play-smoke tests/smoke.cpp)
  target_include_directories(remote-play-smoke SYSTEM PRIVATE
    "${OBS_SOURCE}/libobs" "${OBS_SOURCE}/frontend/api" "${CMAKE_CURRENT_BINARY_DIR}")
  target_link_libraries(remote-play-smoke PRIVATE
    "${OBS_ROOT}/bin/64bit/obs.dll" "${OBS_ROOT}/bin/64bit/obs-frontend-api.dll")
  add_test(NAME remote-play-smoke COMMAND remote-play-smoke
    "$<TARGET_FILE:obs-ps5-remoteplay>" "${CMAKE_CURRENT_BINARY_DIR}")
  set_tests_properties(remote-play-smoke PROPERTIES ENVIRONMENT_MODIFICATION
    "PATH=path_list_prepend:${OBS_ROOT}/bin/64bit")
  set_tests_properties(remote-play-smoke PROPERTIES TIMEOUT 20)
endif()

if(BUILD_TESTING)
  add_executable(vsr-bridge-smoke tests/vsr-bridge.cpp src/vsr.cpp)
  target_compile_features(vsr-bridge-smoke PRIVATE cxx_std_20)
  target_compile_definitions(vsr-bridge-smoke PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_include_directories(vsr-bridge-smoke SYSTEM PRIVATE "${FFMPEG_ROOT}/include")
  target_link_libraries(vsr-bridge-smoke PRIVATE
    "${FFMPEG_ROOT}/lib/avutil.lib" "${FFMPEG_ROOT}/lib/swscale.lib")
  add_test(NAME vsr-missing-runtime COMMAND vsr-bridge-smoke)
  set_tests_properties(vsr-missing-runtime PROPERTIES ENVIRONMENT "REMOTEREC_VSR_ADAPTER="
    ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${OBS_ROOT}/bin/64bit" TIMEOUT 20)
endif()

if(BUILD_TESTING AND EXISTS "${FFMPEG_ROOT}/bin/ffmpeg.exe")
  add_executable(recorder-smoke tests/recorder.cpp src/recorder.cpp)
  target_compile_features(recorder-smoke PRIVATE cxx_std_20)
  target_include_directories(recorder-smoke SYSTEM PRIVATE
    "${FFMPEG_ROOT}/include" "${CHIAKI_SOURCE}/lib/include" "${CMAKE_CURRENT_BINARY_DIR}/chiaki/lib/include")
  target_link_libraries(recorder-smoke PRIVATE
    "${FFMPEG_ROOT}/lib/avcodec.lib" "${FFMPEG_ROOT}/lib/avutil.lib" "${FFMPEG_ROOT}/lib/avformat.lib")
  add_test(NAME recorder-smoke COMMAND "${CMAKE_COMMAND}"
    "-Dffmpeg=${FFMPEG_ROOT}/bin/ffmpeg.exe" "-Dprogram=$<TARGET_FILE:recorder-smoke>"
    -P "${PROJECT_SOURCE_DIR}/tests/record-fixture.cmake")
  set_tests_properties(recorder-smoke PROPERTIES
    ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${OBS_ROOT}/bin/64bit" TIMEOUT 20)
endif()
