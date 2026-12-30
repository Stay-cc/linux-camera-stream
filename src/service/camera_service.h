#ifndef LCSP_CAMERA_SERVICE_H
#define LCSP_CAMERA_SERVICE_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "frame_queue.h"
#include "protocol/protocol.h"

class CapturePipeline;

namespace lcsp {

class RtspServer;

struct StreamConfig {
    std::string dev = "/dev/video0";
    int width = 640;
    int height = 480;
    int fps = 25;
    int bitrate = 1000000;       // bps
    size_t ringCapacity = 8;     // 帧数
    std::string outFile = "";    // 可选：本地 .h264 输出
    std::string rtspUrl = "";    // 可选：外部 RTSP 推流地址（优先于内置服务）
    int rtspPort = 8554;         // 内置 RTSP 服务端口；0 表示关闭（M4）
    std::string rtspHost = "127.0.0.1"; // 返回给客户端的 RTSP 主机名/IP
    QueueMode queueMode = QueueMode::Spsc; // 帧队列类型：spsc（默认）或 locked
};

struct DeviceInfo {
    std::string model = "LCSP-Camera";
    std::string firmware = "0.1.0-m2";
    std::string serial = "LCSP-0001";
};

// 相机业务服务：
//   - 维护流状态机（IDLE / STARTING / STREAMING / STOPPING / ERROR）
//   - 管理 CapturePipeline 的启停与统计快照
//   - 将协议请求映射为业务动作，返回 RESPONSE Frame
// M2 阶段用一把互斥锁串行化所有请求（后续可替换为单线程命令队列）。
class CameraService {
public:
    CameraService(const StreamConfig& config, const DeviceInfo& device);
    ~CameraService();

    // 处理一个 REQUEST Frame，返回对应的 RESPONSE Frame（seq 回显）。
    // 处理过程中产生的 EVENT（状态变化、参数变化等）通过事件回调异步发出。
    Frame handleRequest(const Frame& request);

    // 设置事件回调（在请求处理线程中调用；ControlServer 用它来广播 EVENT）
    void setEventCallback(const std::function<void(const Frame&)>& callback);

    // 约每秒由 ControlServer 调用一次：若正在流式传输，构造 EVENT_STREAM_STATS。
    bool buildStatsEvent(Frame& out);

    StreamState state() const;
    StreamConfig config() const;

private:
    Frame handleRequestLocked(const Frame& request, std::vector<Frame>& events);
    void stopPipelineLocked();
    void cleanupPipelineLocked();

    mutable std::mutex m_mutex;
    StreamConfig m_config;
    DeviceInfo m_device;
    StreamState m_state = StreamState::Idle;
    std::string m_streamUrl;
    std::string m_lastError;

    std::unique_ptr<CapturePipeline> m_pipeline;
    std::unique_ptr<RtspServer> m_rtspServer;

    // 流水线销毁后保留最后一次统计（供 IDLE/ERROR 状态查询）
    uint64_t m_lastFrames = 0;
    uint64_t m_lastDropped = 0;
    uint16_t m_lastFpsX100 = 0;

    std::mutex m_eventMutex;
    std::function<void(const Frame&)> m_eventCallback;
};

} // namespace lcsp

#endif // LCSP_CAMERA_SERVICE_H
