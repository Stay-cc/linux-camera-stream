#ifndef CAPTURE_PIPELINE_H
#define CAPTURE_PIPELINE_H

#include <string>
#include <thread>
#include <atomic>
#include <memory>
#include <fstream>
#include <functional>
#include <mutex>

#include "camera_capture.h"
#include "frame_queue.h"
#include "h264_encoder.h"
#include "rtsp_pusher.h"

// 多线程采集流水线（第 4 周）
//
// 架构：
//   采集线程（生产者） ──push──> 帧队列 ──pop──> 处理线程（消费者）
//                                                  │
//                                       H.264 编码 -> 写文件/RTSP推流
//
// 采集线程从摄像头持续抓帧，处理线程从队列取帧，
// 通过 H264Encoder 编码成 H.264，可写入文件或通过 RtspPusher 推流。
//
// 帧队列可选（见 frame_queue.h）：
//   - locked：mutex + 条件变量，满则阻塞，不丢帧；
//   - spsc  ：无锁单生产者单消费者队列（默认），满则丢新帧并计数，
//             采集线程不会被编码慢拖住。
//   - 用 std::atomic<bool> 作为退出标志，close() 唤醒等待线程，安全退出。

class CapturePipeline {
public:
    // dev: 设备路径；width/height: 分辨率；bufferCapacity: 环形缓冲区容量（帧数）
    // outFile: H.264 输出文件路径（为空则不写文件）
    // rtspUrl: RTSP 推流地址（为空则不推流）
    // fps: 编码帧率；bitrate: 编码码率(bps)
    // queueMode: 帧队列类型，默认 SPSC 无锁队列；传 QueueMode::Locked 可切回加锁版
    CapturePipeline(const std::string& dev, int width, int height,
                    size_t bufferCapacity, const std::string& outFile,
                    const std::string& rtspUrl, int fps, int bitrate,
                    QueueMode queueMode = QueueMode::Spsc);
    ~CapturePipeline();

    // 启动采集线程和处理线程
    bool start();
    // 请求停止（非阻塞，设置退出标志）
    void stop();
    // 等待两个线程完全结束
    void join();

    // 已采集的总帧数（抓帧成功即计数）
    uint64_t totalFrames() const { return m_totalFrames.load(); }
    // 已编码并输出的帧数（处理线程统计，用于计算输出帧率）
    uint64_t processedFrames() const { return m_processedFrames.load(); }
    // 丢弃/失败帧数 = 抓帧/编码失败 + 队列满丢弃的新帧
    uint64_t droppedFrames() const {
        return m_droppedFrames.load() + m_queueDrops.load();
    }
    // 因队列满被丢弃的新帧数（仅 SPSC 队列会出现）
    uint64_t queueDroppedFrames() const { return m_queueDrops.load(); }
    // 最近统计窗口（默认最近 600 帧）内的单帧编码耗时（毫秒）
    double encodeAvgMs() const { return m_encodeAvgMs.load(); }
    double encodeP95Ms() const { return m_encodeP95Ms.load(); }
    double encodeP99Ms() const { return m_encodeP99Ms.load(); }
    double encodeMaxMs() const { return m_encodeMaxMs.load(); }
    // 设备断连重连统计：成功恢复出帧次数 / 重开尝试次数 / 是否正在重连
    uint64_t reconnectCount() const { return m_reconnectCount.load(); }
    uint64_t reconnectAttempts() const { return m_reconnectAttempts.load(); }
    bool isReconnecting() const { return m_reconnecting.load(); }
    // 实时帧率（处理线程按已编码帧数统计）
    double fps() const { return m_fps.load(); }
    // 实时帧率 × 100（协议 ACTUAL_FPS_X100，避免浮点）
    uint16_t actualFpsX100() const { return m_fpsX100.load(); }
    // 流水线是否处于运行状态
    bool isRunning() const { return m_running.load(); }

    // 队列信息（调试/README 基准用）
    const char* queueName() const { return m_queue ? m_queue->name() : "none"; }
    size_t queueCapacity() const { return m_queue ? m_queue->capacity() : 0; }
    QueueMode queueMode() const { return m_queueMode; }

    // 相机控制项接口（转发到 CameraCapture；运行中可由服务线程调用）
    bool queryControl(uint32_t cid, ControlInfo& info, int* error = nullptr);
    bool getControl(uint32_t cid, int32_t& value, int* error = nullptr);
    bool setControl(uint32_t cid, int32_t value, int32_t& effective, int* error = nullptr);

    // 编码后数据回调（data 为 H.264 Annex-B，frameIndex 为递增帧序号；
    // 供内置 RTSP/RTP 服务端使用，在编码线程中调用）
    typedef std::function<void(const uint8_t*, size_t, uint32_t)> EncodedCallback;
    void setEncodedCallback(const EncodedCallback& callback) { m_encodedCallback = callback; }

private:
    void captureLoop();   // 采集线程主循环
    void processLoop();   // 处理线程主循环
    // 关闭设备并按退避间隔重试打开，成功返回 true；m_running 变 false 时返回 false
    bool reconnectCamera();

    CameraCapture m_camera;                 // V4L2 采集
    std::unique_ptr<IFrameQueue> m_queue;   // 帧队列（locked 或 spsc）
    QueueMode m_queueMode = QueueMode::Spsc;
    H264Encoder m_encoder;                  // H.264 编码器
    RtspPusher m_pusher;                    // RTSP 推流器（外部 URL 模式）
    EncodedCallback m_encodedCallback;      // 编码数据回调（内置 RTSP 服务端模式）

    std::thread m_captureThread;
    std::thread m_processThread;

    std::atomic<bool> m_running{false};       // 运行/退出标志
    std::atomic<uint64_t> m_totalFrames{0};   // 累计采集帧数
    std::atomic<uint64_t> m_processedFrames{0}; // 累计已编码帧数
    std::atomic<uint64_t> m_droppedFrames{0}; // 抓帧/编码失败帧数
    std::atomic<uint64_t> m_queueDrops{0};    // 队列满丢弃的新帧数
    std::atomic<uint64_t> m_reconnectCount{0};    // 重连后成功恢复出帧的次数
    std::atomic<uint64_t> m_reconnectAttempts{0}; // 重开设备的尝试次数
    std::atomic<bool> m_reconnecting{false};      // 是否处于重连/等待恢复出帧状态

    // 帧率/编码耗时统计（处理线程写、服务线程读，使用原子量避免数据竞争）
    std::atomic<double> m_fps{0.0};
    std::atomic<uint16_t> m_fpsX100{0};
    std::atomic<double> m_encodeAvgMs{0.0};
    std::atomic<double> m_encodeP95Ms{0.0};
    std::atomic<double> m_encodeP99Ms{0.0};
    std::atomic<double> m_encodeMaxMs{0.0};

    std::string m_dev;
    std::string m_outFile;
    std::string m_rtspUrl;
    std::ofstream m_outStream;              // H.264 输出文件流
    int m_width = 0;
    int m_height = 0;
    int m_fpsParam = 0;
    int m_bitrate = 0;
    // 仅用于压测的测试钩子（环境变量 LCSP_ENCODE_DELAY_MS）：模拟慢编码，默认 0
    int m_simulatedEncodeDelayMs = 0;
    // 重连参数（可用环境变量覆盖，便于在 v4l2loopback 环境测试）
    int m_reconnectFailThreshold = 10;   // 连续抓帧失败多少次判定断连（默认约 1s）
    int m_reconnectBackoffMs = 500;      // 首次重试间隔
    int m_reconnectBackoffMaxMs = 5000;  // 最大重试间隔
    // 保护相机 open/close 与参数控制 ioctl，避免重连关闭设备时控制线程访问失效 fd
    std::mutex m_cameraMutex;
    bool m_started = false;
};

#endif // CAPTURE_PIPELINE_H
