cmake_minimum_required(VERSION 3.28)
project(PokotoReplayPlugin VERSION 1.1.0 LANGUAGES C CXX)

if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_C_COMPILER_ARCHITECTURE_ID STREQUAL "x64"
   OR NOT CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL "x64")
  message(FATAL_ERROR "PokotoReplayPlugin requires MSVC targeting Windows x64.")
endif()

enable_language(RC)

set(OBS_SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}/../OBS-Studio-33.0.3-Sources")
set(OBS_SDK_DIR "${CMAKE_CURRENT_LIST_DIR}/../OBS-SDK")
set(OBS_DEPENDENCIES_DIR "${CMAKE_CURRENT_LIST_DIR}/../OBS-Dependencies")
set(REPLAYCORE_SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}/../../PokotoReplayPlayer/ReplayCore")

foreach(required_file
	"${OBS_SOURCE_DIR}/libobs/obs-module.h"
    "${OBS_SOURCE_DIR}/plugins/obs-websocket/lib/obs-websocket-api.h"
	"${OBS_SDK_DIR}/obsconfig.h"
	"${OBS_SDK_DIR}/obs.lib")
  if(NOT EXISTS "${required_file}")
	message(FATAL_ERROR "Missing required OBS development file: ${required_file}")
  endif()
endforeach()

foreach(required_file
    "${REPLAYCORE_SOURCE_DIR}/VideoDecoder.cpp"
    "${REPLAYCORE_SOURCE_DIR}/ReverseFrameBuffer.cpp"
    "${REPLAYCORE_SOURCE_DIR}/PlaybackController.cpp"
    "${REPLAYCORE_SOURCE_DIR}/ReplayCore.cpp"
    "${OBS_DEPENDENCIES_DIR}/include/libavformat/avformat.h"
    "${OBS_DEPENDENCIES_DIR}/include/libavcodec/avcodec.h"
    "${OBS_DEPENDENCIES_DIR}/include/libavutil/frame.h"
    "${OBS_DEPENDENCIES_DIR}/include/libswscale/swscale.h"
    "${OBS_DEPENDENCIES_DIR}/lib/avformat.lib"
    "${OBS_DEPENDENCIES_DIR}/lib/avcodec.lib"
    "${OBS_DEPENDENCIES_DIR}/lib/avutil.lib"
    "${OBS_DEPENDENCIES_DIR}/lib/swscale.lib")
  if(NOT EXISTS "${required_file}")
    message(FATAL_ERROR "Missing ReplayCore or OBS FFmpeg development file: ${required_file}")
  endif()
endforeach()

add_library(ReplayCoreOBS STATIC
  "${REPLAYCORE_SOURCE_DIR}/VideoDecoder.cpp"
  "${REPLAYCORE_SOURCE_DIR}/ReverseFrameBuffer.cpp"
  "${REPLAYCORE_SOURCE_DIR}/PlaybackController.cpp"
  "${REPLAYCORE_SOURCE_DIR}/ReplayCore.cpp")
target_compile_features(ReplayCoreOBS PUBLIC cxx_std_20)
target_include_directories(ReplayCoreOBS
  PUBLIC "${REPLAYCORE_SOURCE_DIR}"
  PRIVATE "${OBS_DEPENDENCIES_DIR}/include")
target_link_libraries(ReplayCoreOBS PRIVATE
  "${OBS_DEPENDENCIES_DIR}/lib/avformat.lib"
  "${OBS_DEPENDENCIES_DIR}/lib/avcodec.lib"
  "${OBS_DEPENDENCIES_DIR}/lib/avutil.lib")

add_library(pokoto-replay-player MODULE
  pokoto-replay-player.c
  replay-frame-worker.cpp
  replay-buffer-detector.cpp
  osrc-external-replay.cpp
  obs-sport-replay-player.rc)
set_target_properties(pokoto-replay-player PROPERTIES PREFIX "" OUTPUT_NAME "obs-sport-replay-player")
target_include_directories(pokoto-replay-player PRIVATE
  "${OBS_SOURCE_DIR}/libobs"
  "${OBS_SOURCE_DIR}/plugins/obs-websocket/lib"
  "${OBS_SOURCE_DIR}/deps/w32-pthreads"
  "${OBS_SDK_DIR}"
  "${OBS_DEPENDENCIES_DIR}/include")
target_link_libraries(pokoto-replay-player PRIVATE
  "${OBS_SDK_DIR}/obs.lib" ReplayCoreOBS "${OBS_DEPENDENCIES_DIR}/lib/swscale.lib")
