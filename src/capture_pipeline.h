#ifndef CAPTURE_PIPELINE_H
#define CAPTURE_PIPELINE_H

#include <string>
#include <thread>
#include <atomic>
#include <memory>
#include <fstream>

#include "camera_capture.h"
#include "ring_buffer.h"
#include "h264_encoder.h"
#include "rtsp_pusher.h"

// 多线程采集流水线（第 4 周）
//
// 架构：
//   采集线程（生产者） ──push──> 环形缓冲区 ──pop──> 处理线程（消费者）
//                                                       │
//                                              H.264 编码 -> 写文件/RTSP推流
//
// 采集线程从摄像头持续抓帧，处理线程从环形缓冲区取帧，
// 通过 H264Encoder 编码成 H.264，可写入文件或通过 RtspPusher 推流。
//
// 线程同步方式（面试重点）：
//   - 环形缓冲区用 mutex + condition_variable 实现生产者-消费者同步
//   - 用 std::atomic<bool> 作为退出标志，安全地通知各线程退出

class CapturePipeline {
public:
    // dev: 设备路径；width/height: 分辨率；bufferCapacity: 环形缓冲区容量（帧数）
    // outFile: H.264 输出文件路径（为空则不写文件）
    // rtspUrl: RTSP 推流地址（为空则不推流）
    // fps: 编码帧率；bitrate: 编码码率(bps)
    CapturePipeline(const std::string& dev, int width, int height,
                    size_t bufferCapacity, const std::string& outFile,
                    const std::string& rtspUrl, int fps, int bitrate);
    ~CapturePipeline();

    // 启动采集线程和处理线程
    bool start();
    // 请求停止（非阻塞，设置退出标志）
    void stop();
    // 等待两个线程完全结束
    void join();

    // 已采集的总帧数
    uint64_t totalFrames() const { return m_totalFrames.load(); }
    // 实时帧率（处理线程统计）
    double fps() const { return m_fps; }

private:
    void captureLoop();   // 采集线程主循环
    void processLoop();   // 处理线程主循环

    CameraCapture m_camera;                 // V4L2 采集
    RingBuffer<std::vector<uint8_t>> m_ring;// 环形缓冲区（存一帧的原始数据）
    H264Encoder m_encoder;                  // H.264 编码器
    RtspPusher m_pusher;                    // RTSP 推流器

    std::thread m_captureThread;
    std::thread m_processThread;

    std::atomic<bool> m_running{false};     // 运行/退出标志
    std::atomic<uint64_t> m_totalFrames{0}; // 累计采集帧数

    // 帧率统计（处理线程专用，单线程访问无需原子）
    double m_fps = 0.0;

    std::string m_dev;
    std::string m_outFile;
    std::string m_rtspUrl;
    std::ofstream m_outStream;              // H.264 输出文件流
    int m_width = 0;
    int m_height = 0;
    int m_fpsParam = 0;
    int m_bitrate = 0;
    bool m_started = false;
};

#endif // CAPTURE_PIPELINE_H
