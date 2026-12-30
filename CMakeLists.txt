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

# ---------------------------------------------------------------------------
# 协议层（LCSP/1）：TLV + 帧编解码（M1）
# ---------------------------------------------------------------------------
add_library(lcsp_protocol STATIC
    src/protocol/tlv.cpp
    src/protocol/frame_codec.cpp
)
target_include_directories(lcsp_protocol PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)

enable_testing()
add_executable(test_protocol tests/test_protocol.cpp)
target_link_libraries(test_protocol PRIVATE lcsp_protocol)
add_test(NAME protocol_tests COMMAND test_protocol)

add_executable(test_rtp_packetizer
    tests/test_rtp_packetizer.cpp
    src/rtsp/rtp_packetizer.cpp
)
target_include_directories(test_rtp_packetizer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME rtp_packetizer_tests COMMAND test_rtp_packetizer)

add_executable(test_spsc_ring_buffer tests/test_spsc_ring_buffer.cpp)
target_link_libraries(test_spsc_ring_buffer PRIVATE Threads::Threads)
add_test(NAME spsc_ring_buffer_tests COMMAND test_spsc_ring_buffer)

add_executable(test_frame_queue tests/test_frame_queue.cpp)
target_link_libraries(test_frame_queue PRIVATE Threads::Threads)
add_test(NAME frame_queue_tests COMMAND test_frame_queue)

# 队列基准：locked vs spsc 吞吐/时延 + 流水线过载模拟
add_executable(bench_queue bench/bench_queue.cpp)
target_link_libraries(bench_queue PRIVATE Threads::Threads)

# ---------------------------------------------------------------------------
# M2：控制面服务端（LCSP/1） + 客户端 CLI
# ---------------------------------------------------------------------------
add_executable(camera_control_server
    src/service_main.cpp
    src/camera_capture.cpp
    src/capture_pipeline.cpp
    src/h264_encoder.cpp
    src/rtsp_pusher.cpp
    src/service/camera_service.cpp
    src/service/control_server.cpp
    src/rtsp/rtp_packetizer.cpp
    src/rtsp/rtsp_server.cpp
)
target_link_libraries(camera_control_server PRIVATE Threads::Threads lcsp_protocol)

if(FFMPEG_FOUND)
    target_include_directories(camera_control_server PRIVATE ${FFMPEG_INCLUDE_DIRS})
    target_link_libraries(camera_control_server PRIVATE ${FFMPEG_LIBRARIES})
    target_link_directories(camera_control_server PRIVATE ${FFMPEG_LIBRARY_DIRS})
endif()

add_executable(camera_cli
    src/tools/camera_cli.cpp
    src/client/camera_client.cpp
)
target_link_libraries(camera_cli PRIVATE Threads::Threads lcsp_protocol)
