cmake_minimum_required(VERSION 3.10)
project(linux_camera_stream CXX)

set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 关闭一些常见警告的干扰，保留关键告警
add_compile_options(-Wall -Wextra)

# 查找 FFmpeg（后续第 3/4 周会用到，先预留，找不到也不阻塞编译）
find_package(PkgConfig)
if(PKG_CONFIG_FOUND)
    pkg_check_modules(FFMPEG QUIET libavcodec libavformat libavutil libswscale)
endif()

include_directories(${CMAKE_CURRENT_SOURCE_DIR}/src)

# 可执行目标（第 4 周：连续采集 + H.264 编码 + RTSP 推流）
add_executable(capture_stream
    src/main.cpp
    src/camera_capture.cpp
    src/capture_pipeline.cpp
    src/h264_encoder.cpp
    src/rtsp_pusher.cpp
)

# 链接 pthread
find_package(Threads REQUIRED)
target_link_libraries(capture_stream PRIVATE Threads::Threads)

# 如果找到了 FFmpeg，就链接上（后续周次会用到）
if(FFMPEG_FOUND)
    target_include_directories(capture_stream PRIVATE ${FFMPEG_INCLUDE_DIRS})
    target_link_libraries(capture_stream PRIVATE ${FFMPEG_LIBRARIES})
    target_link_directories(capture_stream PRIVATE ${FFMPEG_LIBRARY_DIRS})
endif()

message(STATUS "FFmpeg found: ${FFMPEG_FOUND}")
